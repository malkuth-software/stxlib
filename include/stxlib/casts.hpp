#pragma once

// The cast helpers (STXC B1; ledger B2, gate G2): one helper per kind of
// pointer conversion the house rule admits. The rule, as the owner quoted
// it: "Pointer casting is permitted, provided the conversion respects
// alignment, object lifetime, aliasing and representation requirements."
//
// Outside the host surface and the allocator zone every pointer
// reinterpretation goes through one of these (the cast zone gate,
// tools/check_casts.py, refuses a raw reinterpret_cast, C-style pointer
// cast or pointer-integer cast anywhere else). Each helper carries its own
// proof as constraints, so a wrong use does not compile; none costs
// anything at run time: each compiles to the conversion it replaces.
//
//   byte_view<Byte>(object)           an object's bytes, as char or unsigned
//                                     char (the two byte types a program
//                                     may read any object through); const
//                                     and volatile are kept. A std::byte
//                                     view is std::as_bytes or
//                                     std::as_writable_bytes over a span.
//   address_value(object)             an object's address as a uptr: for
//                                     ordering, overlap tests and hashing,
//                                     never to make a pointer again.
//   storage_as<Object>(storage, i)    the live Object in slot i of a
//                                     StorageFor<Object, Count>; laundered,
//                                     and aligned by the storage's type.
//   storage_as<Object, Alignment>(bytes)
//                                     the live Object at bytes whose
//                                     alignment the caller guarantees as
//                                     the constant Alignment; laundered.
//   first_member_of<Owner>(member)    the standard-layout owner whose only
//                                     member `member` is (the capability of
//                                     a property cell or view).
//   erase_function(function)          a function pointer stored as one type
//   restore_function<Function>(erased) and restored to the exact type it was
//                                     made from.
//   function_identity(function)       a function's address as an untyped
//                                     identity, for a lookup only.
//
// Why each is sound:
// - byte_view: [basic.lval]/11 lets any object be read through char or
//   unsigned char; std::byte is the third type, reached through the
//   standard's span functions (no standard header here: AGENTS.md).
// - address_value: [expr.reinterpret.cast]/4, a pointer to an integer large
//   enough to hold it. The value carries no provenance back.
// - storage_as: [basic.life]/8 and [ptr.launder]. The object must have been
//   created in the storage (placement new, construct()); the result is
//   laundered, so it refers to that object and not to the storage's bytes.
//   Alignment is proved from types: StorageFor<Object, N> is
//   alignas(Object), and a slot is a multiple of sizeof(Object) from its
//   start; the pointer form takes a declared alignment constant and requires
//   it to be a multiple of alignof(Object).
// - first_member_of: [basic.compound]/4, a standard-layout class object and
//   its first non-static data member are pointer-interconvertible. The
//   member's name is not known here, so offsetof cannot be spelled; equal
//   size and alignment prove instead that the member is the owner's only
//   data member, which in a standard-layout class lies at offset 0.
// - erase_function / restore_function: [expr.reinterpret.cast]/6, a
//   function pointer converted to another function pointer type and back
//   to its original type yields the original pointer. Calling it through
//   any other type is undefined, so the restore names the exact type; keep
//   both conversions next to one alias of that type.
// - function_identity: [expr.reinterpret.cast]/8, conditionally supported,
//   supported on every STXlib target (POSIX requires it for dlsym). The
//   identity is compared or looked up, never dereferenced or called.
//
// The helpers are constexpr function templates: a reinterpret_cast never
// evaluates at compile time, so a call is never a constant expression, but
// a constexpr function may call one on its run-time path.

#include "stxlib/types.hpp"

namespace stxlib {

namespace detail {

template <typename Type>
inline constexpr bool cast_byte_type = __is_same(__remove_cv(Type), char) || __is_same(__remove_cv(Type), unsigned char);

// A storage byte: a byte type, or a scoped enumeration over unsigned char
// (std::byte, which a public header here cannot name). Only storage_as
// takes it, as the address of storage, never to read through.
template <typename Type, bool = __is_enum(Type)>
inline constexpr bool cast_byte_enumeration = false;
template <typename Type>
inline constexpr bool cast_byte_enumeration<Type, true> =
    __is_same(__underlying_type(Type), unsigned char) && !__is_convertible(Type, unsigned char);

template <typename Type>
inline constexpr bool cast_storage_byte = cast_byte_type<Type> || cast_byte_enumeration<__remove_cv(Type)>;

// `To` keeps every cv-qualifier `From` has.
template <typename To, typename From>
inline constexpr bool cast_keeps_cv = (!__is_const(From) || __is_const(To)) && (!__is_volatile(From) || __is_volatile(To));

} // namespace detail

// ---- byte_view ---------------------------------------------------------------

// The bytes of the object (or objects) at `object`, as `Byte`, which is
// char or unsigned char, cv-qualified at least as `object` is. The count
// of bytes is the caller's, as with any pointer. A variable template of
// function objects: Byte is named (byte_view<char>(object)), Object is
// deduced.
template <typename Byte>
struct byte_view_t final {
    template <typename Object>
        requires detail::cast_byte_type<Byte> && detail::cast_keeps_cv<Byte, Object> && (!__is_function(Object))
    [[nodiscard]] constexpr Byte* operator()(Object* const object) const noexcept {
        Byte* const bytes = reinterpret_cast<Byte*>(object);
        return bytes;
    }
};
template <typename Byte>
inline constexpr byte_view_t<Byte> byte_view{};

// ---- address_value -----------------------------------------------------------

// The address of `object` as an integer: for ordering, overlap tests,
// alignment tests and hashing. Never converted back to a pointer (the
// allocator zone is the only place an integer becomes a pointer).
struct address_value_t final {
    template <typename Object>
        requires(!__is_function(Object))
    [[nodiscard]] constexpr uptr operator()(Object* const object) const noexcept {
        const uptr address = reinterpret_cast<uptr>(object);
        return address;
    }
};
inline constexpr address_value_t address_value{};

// ---- storage_as --------------------------------------------------------------

// Raw storage for Count objects of type Object: aligned for Object, slot i
// at byte i * sizeof(Object). It holds no object until one is created in a
// slot (storage_slot, then construct() or placement new).
template <typename Object, usize Count>
struct alignas(Object) StorageFor final {
    static_assert(Count > 0, "storage for at least one object");
    Byte bytes[sizeof(Object) * Count];
};

// The address of slot `index`, for creating an Object there. Requirement:
// index < Count (the caller's ring or table arithmetic).
struct storage_slot_t final {
    template <typename Object, usize Count>
    [[nodiscard]] constexpr void* operator()(StorageFor<Object, Count>& storage, const usize index) const noexcept {
        void* const slot = static_cast<void*>(storage.bytes + index * sizeof(Object));
        return slot;
    }
};
inline constexpr storage_slot_t storage_slot{};

// The live Object in slot `index`. Requirement: index < Count, and an
// Object was created in that slot and has not been destroyed. (This was
// storage_as(storage, index); storage_as names the form below, whose
// Object and Alignment are written, and one name cannot be both an object
// and a variable template.)
struct storage_object_t final {
    template <typename Object, usize Count>
    [[nodiscard]] constexpr Object* operator()(StorageFor<Object, Count>& storage, const usize index) const noexcept {
        static_assert(alignof(StorageFor<Object, Count>) % alignof(Object) == 0, "the storage is aligned for Object");
        static_assert(sizeof(Object) % alignof(Object) == 0, "every slot is aligned for Object");
        Object* const slot = reinterpret_cast<Object*>(storage.bytes + index * sizeof(Object));
        Object* const object = __builtin_launder(slot);
        return object;
    }

    template <typename Object, usize Count>
    [[nodiscard]] constexpr const Object* operator()(const StorageFor<Object, Count>& storage,
                                                     const usize index) const noexcept {
        static_assert(alignof(StorageFor<Object, Count>) % alignof(Object) == 0, "the storage is aligned for Object");
        static_assert(sizeof(Object) % alignof(Object) == 0, "every slot is aligned for Object");
        const Object* const slot = reinterpret_cast<const Object*>(storage.bytes + index * sizeof(Object));
        const Object* const object = __builtin_launder(slot);
        return object;
    }
};
inline constexpr storage_object_t storage_object{};

// The live Object at `bytes`, storage whose alignment the caller
// guarantees as the constant Alignment (a page's, a block's), which must
// be a multiple of alignof(Object). Requirement: an Object was created at
// `bytes` and has not been destroyed. `Byte` is char, unsigned char or
// std::byte; the result keeps its const. A variable template of function
// objects: storage_as<Object, Alignment>(bytes), Byte deduced. The
// requirements stay on the call, so a refused use is a substitution
// failure (tests/casts_tests.cpp, `placed`), not a hard error.
template <typename Object, usize Alignment>
struct storage_as_t final {
    template <typename Byte>
        requires detail::cast_storage_byte<Byte> && detail::cast_keeps_cv<Object, Byte> && (!__is_function(Object)) &&
                 (Alignment > 0) && (Alignment % alignof(Object) == 0)
    [[nodiscard]] constexpr Object* operator()(Byte* const bytes) const noexcept {
        Object* const place = reinterpret_cast<Object*>(bytes);
        Object* const object = __builtin_launder(place);
        return object;
    }
};
template <typename Object, usize Alignment>
inline constexpr storage_as_t<Object, Alignment> storage_as{};

// ---- first_member_of ---------------------------------------------------------

// The Owner whose only data member is `member`. Owner is standard layout,
// with the size and alignment of Member: then `member` is Owner's first
// and only non-static data member, and the two are pointer-interconvertible.
template <typename Owner, typename Member>
inline constexpr bool cast_only_member = __is_standard_layout(Owner) && sizeof(Owner) == sizeof(Member) &&
                                         alignof(Owner) == alignof(Member) && !__is_reference(Member);

// A variable template of function objects: first_member_of<Owner>(member),
// Member deduced.
template <typename Owner>
struct first_member_of_t final {
    template <typename Member>
        requires(!__is_const(Member)) && cast_only_member<Owner, Member>
    [[nodiscard]] constexpr Owner& operator()(Member& member) const noexcept {
        Owner* const owner = reinterpret_cast<Owner*>(__builtin_addressof(member));
        return *owner;
    }

    template <typename Member>
        requires cast_only_member<Owner, Member>
    [[nodiscard]] constexpr const Owner& operator()(const Member& member) const noexcept {
        const Owner* const owner = reinterpret_cast<const Owner*>(__builtin_addressof(member));
        return *owner;
    }
};
template <typename Owner>
inline constexpr first_member_of_t<Owner> first_member_of{};

// ---- the typed function handle -------------------------------------------

// A function pointer of any type, stored as this one type. It is called only
// after restore_function gives back the exact type it was made from.
using ErasedFunction = void (*)();

struct erase_function_t final {
    template <typename Function>
        requires(__is_function(Function))
    [[nodiscard]] constexpr ErasedFunction operator()(Function* const function) const noexcept {
        const ErasedFunction erased = reinterpret_cast<ErasedFunction>(function);
        return erased;
    }
};
inline constexpr erase_function_t erase_function{};

// `Function` is the exact type erase_function was given; any other type
// makes the call through the result undefined. A variable template of
// function objects: restore_function<Function>(erased).
template <typename Function>
    requires(__is_function(Function))
struct restore_function_t final {
    [[nodiscard]] constexpr Function* operator()(const ErasedFunction erased) const noexcept {
        Function* const function = reinterpret_cast<Function*>(erased);
        return function;
    }
};
template <typename Function>
    requires(__is_function(Function))
inline constexpr restore_function_t<Function> restore_function{};

// A function's address as an untyped identity: compared, or looked up in
// the image that holds it; never dereferenced and never called.
struct function_identity_t final {
    template <typename Function>
        requires(__is_function(Function))
    [[nodiscard]] constexpr const void* operator()(Function* const function) const noexcept {
        const void* const identity = reinterpret_cast<const void*>(function);
        return identity;
    }
};
inline constexpr function_identity_t function_identity{};

} // namespace stxlib
