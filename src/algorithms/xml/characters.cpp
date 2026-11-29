// stxlib::xml: character classes and UTF-8 (characters.hpp).

#include "algorithms/xml/characters.hpp"

namespace stxlib::xml::detail {

namespace {

[[nodiscard]] bool is_continuation(const u8 byte) noexcept {
    const bool continuation = (byte & 0xC0U) == 0x80U;
    return continuation;
}

[[nodiscard]] bool within(const u32 scalar, const u32 first, const u32 last) noexcept {
    const bool inside = scalar >= first && scalar <= last;
    return inside;
}

} // namespace

DecodedCharacter decode_utf8(const char* const bytes, const usize count, const usize offset) noexcept {
    const DecodedCharacter invalid{};
    const usize available = count - offset;
    const u8 lead = static_cast<u8>(bytes[offset]);
    if (lead < 0x80U) {
        const DecodedCharacter ascii{.scalar = lead, .length = 1};
        return ascii;
    }
    // The second byte's admitted range depends on the lead byte (Unicode
    // table 3-7): this is what rejects overlong forms, surrogates and values
    // above U+10FFFF.
    u32 length = 0;
    u8 second_low = 0x80U;
    u8 second_high = 0xBFU;
    u32 scalar = 0;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2;
        scalar = lead & 0x1FU;
    } else if (lead >= 0xE0U && lead <= 0xEFU) {
        length = 3;
        scalar = lead & 0x0FU;
        if (lead == 0xE0U) second_low = 0xA0U;
        if (lead == 0xEDU) second_high = 0x9FU;
    } else if (lead >= 0xF0U && lead <= 0xF4U) {
        length = 4;
        scalar = lead & 0x07U;
        if (lead == 0xF0U) second_low = 0x90U;
        if (lead == 0xF4U) second_high = 0x8FU;
    } else {
        return invalid;
    }
    if (available < length) return invalid;
    const u8 second = static_cast<u8>(bytes[offset + 1U]);
    if (second < second_low || second > second_high) return invalid;
    scalar = (scalar << 6U) | (second & 0x3FU);
    for (u32 index = 2; index < length; ++index) {
        const u8 next = static_cast<u8>(bytes[offset + index]);
        if (!is_continuation(next)) return invalid;
        scalar = (scalar << 6U) | (next & 0x3FU);
    }
    const DecodedCharacter decoded{.scalar = scalar, .length = length};
    return decoded;
}

bool is_xml_character(const u32 scalar) noexcept {
    if (scalar == 0x9U || scalar == 0xAU || scalar == 0xDU) return true;
    if (within(scalar, 0x20U, 0xD7FFU)) return true;
    if (within(scalar, 0xE000U, 0xFFFDU)) return true;
    const bool supplementary = within(scalar, 0x10000U, 0x10FFFFU);
    return supplementary;
}

bool is_name_start(const u32 scalar) noexcept {
    if (scalar == ':' || scalar == '_') return true;
    if (within(scalar, 'A', 'Z') || within(scalar, 'a', 'z')) return true;
    if (within(scalar, 0xC0U, 0xD6U) || within(scalar, 0xD8U, 0xF6U)) return true;
    if (within(scalar, 0xF8U, 0x2FFU) || within(scalar, 0x370U, 0x37DU)) return true;
    if (within(scalar, 0x37FU, 0x1FFFU) || within(scalar, 0x200CU, 0x200DU)) return true;
    if (within(scalar, 0x2070U, 0x218FU) || within(scalar, 0x2C00U, 0x2FEFU)) return true;
    if (within(scalar, 0x3001U, 0xD7FFU) || within(scalar, 0xF900U, 0xFDCFU)) return true;
    if (within(scalar, 0xFDF0U, 0xFFFDU)) return true;
    const bool supplementary = within(scalar, 0x10000U, 0xEFFFFU);
    return supplementary;
}

bool is_name_character(const u32 scalar) noexcept {
    if (is_name_start(scalar)) return true;
    if (scalar == '-' || scalar == '.' || scalar == 0xB7U) return true;
    if (within(scalar, '0', '9')) return true;
    const bool combining = within(scalar, 0x300U, 0x36FU) || within(scalar, 0x203FU, 0x2040U);
    return combining;
}

Error validate_name(const View<char> name, const usize maximum_bytes) noexcept {
    if (name.empty()) return Error::invalid_name;
    if (name.count() > maximum_bytes) return Error::name_too_long;
    const char* const bytes = name.data();
    const usize count = name.count();
    usize offset = 0;
    bool first = true;
    while (offset < count) {
        const DecodedCharacter decoded = decode_utf8(bytes, count, offset);
        if (decoded.length == 0U) return Error::invalid_utf8;
        const bool admitted = first ? is_name_start(decoded.scalar) : is_name_character(decoded.scalar);
        if (!admitted) return Error::invalid_name;
        first = false;
        offset += decoded.length;
    }
    return Error::none;
}

Error validate_characters(const View<char> text) noexcept {
    const char* const bytes = text.data();
    const usize count = text.count();
    usize offset = 0;
    while (offset < count) {
        const DecodedCharacter decoded = decode_utf8(bytes, count, offset);
        if (decoded.length == 0U) return Error::invalid_utf8;
        if (!is_xml_character(decoded.scalar)) return Error::invalid_character;
        offset += decoded.length;
    }
    return Error::none;
}

usize encode_utf8(const u32 scalar, char* const out) noexcept {
    if (scalar < 0x80U) {
        out[0] = static_cast<char>(scalar);
        return 1;
    }
    if (scalar < 0x800U) {
        out[0] = static_cast<char>(0xC0U | (scalar >> 6U));
        out[1] = static_cast<char>(0x80U | (scalar & 0x3FU));
        return 2;
    }
    if (scalar < 0x10000U) {
        out[0] = static_cast<char>(0xE0U | (scalar >> 12U));
        out[1] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
        out[2] = static_cast<char>(0x80U | (scalar & 0x3FU));
        return 3;
    }
    out[0] = static_cast<char>(0xF0U | (scalar >> 18U));
    out[1] = static_cast<char>(0x80U | ((scalar >> 12U) & 0x3FU));
    out[2] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
    out[3] = static_cast<char>(0x80U | (scalar & 0x3FU));
    return 4;
}

} // namespace stxlib::xml::detail
