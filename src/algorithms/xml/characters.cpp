// stxlib::xml: character classes and UTF-8 (characters.hpp).

#include "algorithms/xml/characters.hpp"
#include "algorithms/xml/core.hpp"

namespace stxlib::xml::detail {

namespace {

[[nodiscard]] bool within(const u32 scalar, const u32 first, const u32 last) noexcept {
    const bool inside = scalar >= first && scalar <= last;
    return inside;
}

} // namespace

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
        const u8 byte = static_cast<u8>(bytes[offset]);
        if (byte < 128U) {
            if (!ascii_name_byte(byte, first)) { return Error::invalid_name; }
            first = false;
            ++offset;
            continue;
        }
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
