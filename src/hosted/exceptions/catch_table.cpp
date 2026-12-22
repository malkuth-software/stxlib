// The compiler's catch table, one format on every platform: the language
// specific data area of the Itanium C++ ABI's exception handling ("Exception
// Handling Tables", itanium-cxx-abi.github.io/cxx-abi/exceptions.pdf). Per
// call that may throw: where its landing pad is and which clauses it has.
//
// Layout: the landing pads' base (absent: the function's start), the type
// table's encoding and distance, then the call sites (start, length, pad,
// action), the action records (a filter and the way to the next), and the
// type table, which is indexed backwards from its end.

#include "hosted/exceptions/reading.hpp"
#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS)

namespace stxlib::exceptions {

namespace {

struct Table final {
    uptr landing_base{0};
    const Byte* types{nullptr};
    u8 type_encoding{pointer_absent};
    u8 site_encoding{0};
    const Byte* sites{nullptr};
    const Byte* actions{nullptr};
};

bool read_header(const Frame& frame, Table& table) noexcept {
    const Byte* cursor = frame.catches;
    const u8 landing_encoding = take<u8>(cursor);
    table.landing_base = frame.start;
    if (landing_encoding != pointer_absent && !take_pointer(cursor, landing_encoding, 0, table.landing_base)) return false;
    table.type_encoding = take<u8>(cursor);
    if (table.type_encoding != pointer_absent) {
        const u64 distance = take_unsigned(cursor);
        table.types = cursor + distance;
    }
    table.site_encoding = take<u8>(cursor);
    const u64 bytes = take_unsigned(cursor);
    table.sites = cursor;
    table.actions = cursor + bytes;
    return true;
}

// Walks one call's clauses in the order they were written.
Catch match_clauses(const Table& table, const u64 first_action, const uptr clause_image, const Shared* const shared,
                    const uptr landing) noexcept {
    Catch result{CatchKind::nothing, landing, 0, nullptr};
    const usize clause_bytes = pointer_bytes(table.type_encoding);
    const Byte* cursor = table.actions + first_action - 1; // 1 is the first record's first byte
    while (true) {
        const i64 filter = take_signed(cursor);
        const Byte* const next_field = cursor;
        const i64 next = take_signed(cursor);
        if (filter == 0) {
            result.kind = CatchKind::cleanup;
        } else if (filter < 0 || clause_bytes == 0) {
            // An exception specification listing types, which C++17 removed.
            result.kind = CatchKind::unreadable;
            return result;
        } else {
            const Byte* entry = table.types - static_cast<usize>(filter) * clause_bytes;
            uptr clause = 0;
            if (!take_pointer(entry, table.type_encoding, 0, clause)) {
                result.kind = CatchKind::unreadable;
                return result;
            }
            bool takes = false;
            if (clause == 0) {
                takes = true;
                result.received = shared == nullptr ? nullptr : (*shared).object;
            } else if (shared != nullptr) {
                takes = clause_takes(reinterpret_cast<const void*>(clause), clause_image, (*shared).type,
                                     (*shared).object, result.received);
            }
            if (takes) {
                result.kind = CatchKind::handler;
                result.selector = filter;
                return result;
            }
        }
        if (next == 0) return result;
        cursor = next_field + next;
    }
}

} // namespace

Catch look_up(const Module& module, const Frame& frame, const uptr address, const Shared* const shared) noexcept {
    Catch result{};
    if (frame.catches == nullptr) return result;
    Table table{};
    if (!read_header(frame, table)) {
        result.kind = CatchKind::unreadable;
        return result;
    }
    const uptr offset = address - 1 - frame.start;
    const Byte* cursor = table.sites;
    while (cursor < table.actions) {
        uptr start = 0;
        uptr length = 0;
        uptr pad = 0;
        if (!take_pointer(cursor, table.site_encoding, 0, start) || !take_pointer(cursor, table.site_encoding, 0, length) ||
            !take_pointer(cursor, table.site_encoding, 0, pad)) {
            result.kind = CatchKind::unreadable;
            return result;
        }
        const u64 action = take_unsigned(cursor);
        if (offset < start) break; // the sites are in address order
        if (offset - start >= length) continue;
        if (pad == 0) return result;
        const uptr landing = table.landing_base + pad;
        if (action == 0) {
            result.kind = CatchKind::cleanup;
            result.landing = landing;
            return result;
        }
        result = match_clauses(table, action, module.base, shared, landing);
        return result;
    }
    // A call the table does not list may not throw.
    result.kind = CatchKind::forbidden;
    return result;
}

} // namespace stxlib::exceptions

#endif
