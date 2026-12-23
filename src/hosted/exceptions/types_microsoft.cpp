// Whether a clause takes a thrown type, on the Microsoft object ABI. The
// compiler lists with each throw every type a handler may name for it
// (the type, its unambiguous public bases, void* for an object pointer), so
// matching is a comparison of names; a derived class's hierarchy is not
// walked. The clause is ours (our clang's STX personality): the handler's
// qualifiers and its type's descriptor.

#include "hosted/exceptions/microsoft.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/windows/msvc_runtime/system_interim.h"

namespace stxlib::exceptions {

namespace {

using namespace msvc_runtime;

struct Clause final {
    u32 qualifiers;
    ImageOffset type;
};

constexpr u32 all_qualifiers = throw_is_const | throw_is_volatile | throw_is_unaligned;

const TypeDescriptor& descriptor_at(const uptr image, const ImageOffset offset) noexcept {
    const TypeDescriptor& result = *reinterpret_cast<const TypeDescriptor*>(resolve(image, offset));
    return result;
}

const CatchableTypeArray& catchable_types(const ThrownType& type) noexcept {
    const ThrowInfo& info = *static_cast<const ThrowInfo*>(type.information);
    const CatchableTypeArray& result =
        *reinterpret_cast<const CatchableTypeArray*>(resolve(type.image, info.catchable_type_array));
    return result;
}

// ".P...": a pointer to an object or a function, whose handler receives the
// pointer itself. A pointer to member (".P8...", ".PEQ..." to ".PET...") is
// held like any other value.
bool names_pointer(const char* const name) noexcept {
    if (name[0] != '.' || name[1] != 'P') return false;
    if (name[2] == '8') return false;
    if (name[2] == 'E' && name[3] >= 'Q' && name[3] <= 'T') return false;
    return true;
}

} // namespace

ThrownType thrown_type_of(const ThrowInfo& info) noexcept {
    void* image = nullptr;
    static_cast<void>(RtlPcToFileHeader(const_cast<ThrowInfo*>(&info), &image));
    const ThrownType result{&info, reinterpret_cast<uptr>(image)};
    return result;
}

const CatchableType& exact_type(const ThrownType& type) noexcept {
    const CatchableType& result =
        *reinterpret_cast<const CatchableType*>(resolve(type.image, catchable_types(type).types[0]));
    return result;
}

void (*destructor_of(const ThrownType& type) noexcept)(void*) {
    const ThrowInfo& info = *static_cast<const ThrowInfo*>(type.information);
    const uptr address = reinterpret_cast<uptr>(resolve(type.image, info.cleanup));
    void (*const result)(void*) = reinterpret_cast<void (*)(void*)>(address);
    return result;
}

const char* type_name(const ThrownType& type) noexcept {
    const char* const result = descriptor_at(type.image, exact_type(type).type).name;
    return result;
}

bool clause_takes(const void* const clause, const uptr clause_image, const ThrownType& type, void* const object,
                  void*& received) noexcept {
    const Clause& wanted = *static_cast<const Clause*>(clause);
    const TypeDescriptor& wanted_type = descriptor_at(clause_image, wanted.type);
    const u32 thrown_qualifiers = (*static_cast<const ThrowInfo*>(type.information)).attributes & all_qualifiers;
    if ((thrown_qualifiers & ~wanted.qualifiers) != 0) return false;
    const CatchableTypeArray& types = catchable_types(type);
    const ImageOffset* const entries = types.types;
    for (i32 index = 0; index < types.count; ++index) {
        const CatchableType& candidate = *reinterpret_cast<const CatchableType*>(resolve(type.image, entries[index]));
        if (!same_type(descriptor_at(type.image, candidate.type), wanted_type)) continue;
        Byte* target = static_cast<Byte*>(object);
        if (names_pointer(wanted_type.name)) __builtin_memcpy(&target, object, sizeof(target));
        received = target == nullptr ? nullptr : displace(target, candidate.displacement);
        return true;
    }
    return false;
}

} // namespace stxlib::exceptions

#endif
