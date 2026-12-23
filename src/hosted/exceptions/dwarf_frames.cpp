// DWARF call frame information as .eh_frame holds it: every function on
// ELF, and on Apple the few whose prologue the compact form cannot
// describe. Read from the specifications: DWARF 5, section 6.4 ("Call Frame
// Information") and 2.5 (expressions); LSB Core 5.0, "Exception Frames"
// (.eh_frame's differences and augmentations); the register numbers of the
// System V x86-64 ABI, figure 3.36, and of "DWARF for the Arm 64-bit
// Architecture", section 4.1.
//
// Our own functions use a small part of it. Hand-written assembly and the
// C library's functions, which the outside walk also passes
// (outside_walk.cpp), use a little more, expressions among it.

#include "hosted/exceptions/itanium.hpp"
#include "hosted/exceptions/reading.hpp"
#include "hosted/exceptions/signed_return.hpp"

#include "core/checked.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && !defined(_MSC_VER)

namespace stxlib::exceptions {

namespace {

// --- registers ---------------------------------------------------------------------

// A register's place in a row; the ones a call does not preserve have none.
constexpr u32 no_column = u32_max;

#if defined(__aarch64__)

constexpr u32 column_count = 40; // x0 to x30, sp, then d8 to d15
constexpr u32 return_column = 30;
constexpr u32 stack_column = 31;
constexpr u32 first_vector = 72; // v8

u32 column_of(const u64 number) noexcept {
    if (number <= stack_column) return static_cast<u32>(number);
    if (number >= first_vector && number < first_vector + 8) return static_cast<u32>(number - first_vector) + 32;
    return no_column;
}

u64& register_at(Context& context, const u32 column) noexcept {
    if (column < stack_column) return context.x[column];
    if (column == stack_column) return context.stack;
    return context.d[column - 32];
}

#else

constexpr u32 column_count = 17; // the sixteen general registers, then the return address
constexpr u32 return_column = 16;
constexpr u32 stack_column = 7;

u32 column_of(const u64 number) noexcept {
    return number < column_count ? static_cast<u32>(number) : no_column;
}

// DWARF numbers rdx 1, rcx 2, rsi 4, rdi 5, rbp 6 and rsp 7; the context has Windows' order.
constexpr u8 context_index[16] = {0, 2, 1, 3, 6, 7, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15};

u64& register_at(Context& context, const u32 column) noexcept {
    if (column == return_column) return context.address;
    return context.general[context_index[column]];
}

#endif

// --- the records -----------------------------------------------------------------------

struct CommonEntry final {
    const Byte* instructions{nullptr};
    const Byte* end{nullptr};
    u64 code_factor{0};
    i64 data_factor{0};
    u8 address_encoding{0};
    u8 table_encoding{pointer_absent};
    uptr personality{0};
    bool augmented{false};
};

struct Description final {
    CommonEntry common{};
    uptr start{0};
    uptr bytes{0};
    const Byte* table{nullptr};
    const Byte* instructions{nullptr};
    const Byte* end{nullptr};
};

bool read_common(const Byte* cursor, CommonEntry& common) noexcept {
    const u32 length = take<u32>(cursor);
    if (length == u32_max) return false; // the 64-bit form
    common.end = cursor + length;
    cursor += 4; // its identifier, 0 in .eh_frame
    const u8 version = take<u8>(cursor);
    const char* const augmentation = reinterpret_cast<const char*>(cursor);
    while (take<u8>(cursor) != 0) {}
    common.code_factor = take_unsigned(cursor);
    common.data_factor = take_signed(cursor);
    const u64 return_register = version == 1 ? take<u8>(cursor) : take_unsigned(cursor);
    if (return_register != return_column) return false;
    if (augmentation[0] == 'z') {
        common.augmented = true;
        const u64 bytes = take_unsigned(cursor);
        const Byte* const instructions = cursor + bytes;
        for (const char* letter = augmentation + 1; *letter != '\0'; ++letter) {
            if (*letter == 'L') {
                common.table_encoding = take<u8>(cursor);
            } else if (*letter == 'R') {
                common.address_encoding = take<u8>(cursor);
            } else if (*letter == 'P') {
                const u8 encoding = take<u8>(cursor);
                if (!take_pointer(cursor, encoding, 0, common.personality)) return false;
            } else if (*letter != 'S' && *letter != 'B') { // a signal's frame; the key an address is signed with
                return false;
            }
        }
        cursor = instructions;
    } else if (augmentation[0] != '\0') {
        return false;
    }
    common.instructions = cursor;
    return true;
}

bool read_description(const Byte* const record, Description& out) noexcept {
    const Byte* cursor = record;
    const u32 length = take<u32>(cursor);
    if (length == u32_max) return false;
    out.end = cursor + length;
    const Byte* const back_from = cursor;
    const u32 back = take<u32>(cursor);
    if (back == 0 || !read_common(back_from - back, out.common)) return false;
    if (!take_pointer(cursor, out.common.address_encoding, 0, out.start)) return false;
    if (!take_pointer(cursor, out.common.address_encoding & pointer_form_mask, 0, out.bytes)) return false;
    if (out.common.augmented) {
        const u64 bytes = take_unsigned(cursor);
        const Byte* const instructions = cursor + bytes;
        if (out.common.table_encoding != pointer_absent) {
            uptr table = 0;
            if (!take_pointer(cursor, out.common.table_encoding, 0, table)) return false;
            out.table = reinterpret_cast<const Byte*>(table);
        }
        cursor = instructions;
    }
    out.instructions = cursor;
    return true;
}

// --- expressions --------------------------------------------------------------------------

// The value an expression leaves, given the values it starts from; false for
// an operation outside the set below. Its arithmetic is modulo 2^64.
STXLIB_MODULAR bool evaluate(const Byte* cursor, Context& context, const u64* const initial, u64& out) noexcept {
    constexpr u32 depth = 16;
    u64 stack[depth];
    u32 count = 0;
    if (initial != nullptr) {
        stack[0] = *initial;
        count = 1;
    }
    const u64 bytes = take_unsigned(cursor);
    const Byte* const end = cursor + bytes;
    while (cursor < end) {
        const u8 operation = take<u8>(cursor);
        u64 pushed = 0;
        if (operation >= 0x30 && operation < 0x50) { // DW_OP_lit0 to lit31
            pushed = operation - 0x30u;
        } else if (operation >= 0x70 && operation < 0x90) { // DW_OP_breg0 to breg31
            const u32 column = column_of(operation - 0x70u);
            if (column == no_column) return false;
            pushed = register_at(context, column) + static_cast<u64>(take_signed(cursor));
        } else {
            switch (operation) {
            case 0x03: pushed = take<u64>(cursor); break;                              // addr
            case 0x08: pushed = take<u8>(cursor); break;                               // const1u
            case 0x09: pushed = static_cast<u64>(static_cast<i64>(take<i8>(cursor))); break;
            case 0x0a: pushed = take<u16>(cursor); break;
            case 0x0b: pushed = static_cast<u64>(static_cast<i64>(take<i16>(cursor))); break;
            case 0x0c: pushed = take<u32>(cursor); break;
            case 0x0d: pushed = static_cast<u64>(static_cast<i64>(take<i32>(cursor))); break;
            case 0x0e:
            case 0x0f: pushed = take<u64>(cursor); break;
            case 0x10: pushed = take_unsigned(cursor); break;                          // constu
            case 0x11: pushed = static_cast<u64>(take_signed(cursor)); break;          // consts
            case 0x92: {                                                               // bregx
                const u32 column = column_of(take_unsigned(cursor));
                if (column == no_column) return false;
                pushed = register_at(context, column) + static_cast<u64>(take_signed(cursor));
                break;
            }
            case 0x12: // dup
                if (count == 0) return false;
                pushed = stack[count - 1];
                break;
            case 0x06: // deref
                if (count == 0) return false;
                stack[count - 1] = read_at<u64>(static_cast<uptr>(stack[count - 1]));
                continue;
            case 0x23: // plus_uconst
                if (count == 0) return false;
                stack[count - 1] += take_unsigned(cursor);
                continue;
            case 0x1a: // and
            case 0x1c: // minus
            case 0x1e: // mul
            case 0x21: // or
            case 0x22: // plus
            case 0x24: // shl
            case 0x25: // shr
            case 0x27: // xor
            case 0x2a: { // ge, signed
                if (count < 2) return false;
                const u64 right = stack[count - 1];
                const u64 left = stack[count - 2];
                count -= 1;
                u64& result = stack[count - 1];
                if (operation == 0x1a) result = left & right;
                if (operation == 0x1c) result = left - right;
                if (operation == 0x1e) result = left * right;
                if (operation == 0x21) result = left | right;
                if (operation == 0x22) result = left + right;
                if (operation == 0x24) result = left << (right & 63);
                if (operation == 0x25) result = left >> (right & 63);
                if (operation == 0x27) result = left ^ right;
                if (operation == 0x2a) result = static_cast<i64>(left) >= static_cast<i64>(right) ? 1 : 0;
                continue;
            }
            default: return false;
            }
        }
        if (count == depth) return false;
        stack[count] = pushed;
        count += 1;
    }
    if (count == 0) return false;
    out = stack[count - 1];
    return true;
}

// --- the row for an address -------------------------------------------------------------------

enum class Rule : u8 {
    same = 0,          // the caller's value is still in the register
    undefined = 1,     // lost; for the return address, the end of the stack
    at_offset = 2,     // saved at the frame address plus value
    is_offset = 3,     // is the frame address plus value
    in_register = 4,   // in the column `value`
    at_expression = 5, // saved where the expression at `value` says
    is_expression = 6,
};

struct Saved final {
    Rule rule;
    i64 value;
};

struct Row final {
    u32 frame_column{no_column};     // the frame address is this register plus frame_offset,
    i64 frame_offset{0};
    const Byte* frame_expression{nullptr}; // or this expression's value
    Saved saved[column_count]{};
    u64 pushed{0}; // bytes of arguments pushed for a call (DW_CFA_GNU_args_size)
};

class RowReader final {
public:
    RowReader(const Description& description, const uptr address) noexcept
        : common_(description.common), address_(address), location_(description.start) {}

    // The common entry's row, then the function's own up to the address.
    [[nodiscard]] bool read(const Description& description) noexcept {
        if (!run(common_.instructions, common_.end, true)) return false;
        initial_ = row_;
        return run(description.instructions, description.end, false);
    }
    [[nodiscard]] const Row& row() const noexcept { return row_; }

private:
    static constexpr u32 kept_capacity = 4;

    void set(const u64 number, const Rule rule, const i64 value) noexcept {
        const u32 column = column_of(number);
        if (column != no_column) row_.saved[column] = Saved{rule, value};
    }
    void restore(const u64 number) noexcept {
        const u32 column = column_of(number);
        if (column != no_column) row_.saved[column] = initial_.saved[column];
    }
    // True when the row before this advance is the one for the address.
    [[nodiscard]] bool advance(const u64 distance) noexcept {
        location_ += distance * common_.code_factor;
        return location_ > address_;
    }
    [[nodiscard]] i64 scaled(const u64 value) const noexcept { return static_cast<i64>(value) * common_.data_factor; }
    [[nodiscard]] static i64 expression(const Byte*& cursor) noexcept {
        const i64 result = static_cast<i64>(reinterpret_cast<uptr>(cursor));
        const u64 bytes = take_unsigned(cursor);
        cursor += bytes;
        return result;
    }

    [[nodiscard]] bool run(const Byte* cursor, const Byte* const end, const bool common) noexcept {
        while (cursor < end) {
            const u8 operation = take<u8>(cursor);
            const u8 low = operation & 0x3f;
            const u8 high = operation >> 6;
            if (high == 1) { // DW_CFA_advance_loc
                if (!common && advance(low)) return true;
                continue;
            }
            if (high == 2) { // DW_CFA_offset
                set(low, Rule::at_offset, scaled(take_unsigned(cursor)));
                continue;
            }
            if (high == 3) { // DW_CFA_restore
                restore(low);
                continue;
            }
            if (operation >= 0x02 && operation <= 0x04) { // DW_CFA_advance_loc1, 2, 4
                u64 distance = 0;
                if (operation == 0x02) distance = take<u8>(cursor);
                if (operation == 0x03) distance = take<u16>(cursor);
                if (operation == 0x04) distance = take<u32>(cursor);
                if (!common && advance(distance)) return true;
                continue;
            }
            if (!run_other(operation, cursor)) return false;
        }
        return true;
    }

    [[nodiscard]] bool run_other(const u8 operation, const Byte*& cursor) noexcept {
        switch (operation) {
        case 0x00: return true; // DW_CFA_nop
        case 0x01: { // DW_CFA_set_loc
            uptr location = 0;
            if (!take_pointer(cursor, common_.address_encoding, 0, location)) return false;
            location_ = location;
            return location_ <= address_; // no compiler of ours writes one; past the address it cannot be undone
        }
        case 0x05: { // DW_CFA_offset_extended
            const u64 number = take_unsigned(cursor);
            set(number, Rule::at_offset, scaled(take_unsigned(cursor)));
            return true;
        }
        case 0x06: restore(take_unsigned(cursor)); return true;
        case 0x07: set(take_unsigned(cursor), Rule::undefined, 0); return true;
        case 0x08: set(take_unsigned(cursor), Rule::same, 0); return true;
        case 0x09: { // DW_CFA_register
            const u64 number = take_unsigned(cursor);
            const u32 other = column_of(take_unsigned(cursor));
            if (other == no_column) return false;
            set(number, Rule::in_register, static_cast<i64>(other));
            return true;
        }
        case 0x0a: // DW_CFA_remember_state
            if (kept_count_ == kept_capacity) return false;
            kept_[kept_count_] = row_;
            kept_count_ += 1;
            return true;
        case 0x0b: // DW_CFA_restore_state
            if (kept_count_ == 0) return false;
            kept_count_ -= 1;
            row_ = kept_[kept_count_];
            return true;
        case 0x0c: // DW_CFA_def_cfa
        case 0x12: { // DW_CFA_def_cfa_sf
            row_.frame_column = column_of(take_unsigned(cursor));
            const i64 offset = operation == 0x0c ? static_cast<i64>(take_unsigned(cursor))
                                                 : take_signed(cursor) * common_.data_factor;
            row_.frame_offset = offset;
            row_.frame_expression = nullptr;
            return row_.frame_column != no_column;
        }
        case 0x0d: // DW_CFA_def_cfa_register
            row_.frame_column = column_of(take_unsigned(cursor));
            row_.frame_expression = nullptr;
            return row_.frame_column != no_column;
        case 0x0e: row_.frame_offset = static_cast<i64>(take_unsigned(cursor)); return true;
        case 0x13: row_.frame_offset = take_signed(cursor) * common_.data_factor; return true;
        case 0x0f: // DW_CFA_def_cfa_expression
            row_.frame_expression = cursor;
            static_cast<void>(expression(cursor));
            return true;
        case 0x10: { // DW_CFA_expression
            const u64 number = take_unsigned(cursor);
            set(number, Rule::at_expression, expression(cursor));
            return true;
        }
        case 0x16: { // DW_CFA_val_expression
            const u64 number = take_unsigned(cursor);
            set(number, Rule::is_expression, expression(cursor));
            return true;
        }
        case 0x11: { // DW_CFA_offset_extended_sf
            const u64 number = take_unsigned(cursor);
            set(number, Rule::at_offset, take_signed(cursor) * common_.data_factor);
            return true;
        }
        case 0x14: { // DW_CFA_val_offset
            const u64 number = take_unsigned(cursor);
            set(number, Rule::is_offset, scaled(take_unsigned(cursor)));
            return true;
        }
        case 0x15: { // DW_CFA_val_offset_sf
            const u64 number = take_unsigned(cursor);
            set(number, Rule::is_offset, take_signed(cursor) * common_.data_factor);
            return true;
        }
        // DW_CFA_AARCH64_negate_ra_state (and its _with_pc form, 0x2c): from
        // here the saved return address is signed. Every one is stripped.
        case 0x2c:
        case 0x2d: return true;
        case 0x2e: row_.pushed = take_unsigned(cursor); return true; // DW_CFA_GNU_args_size
        default: return false;
        }
    }

    const CommonEntry& common_;
    uptr address_;
    uptr location_;
    Row row_{};
    Row initial_{};
    Row kept_[kept_capacity]{};
    u32 kept_count_{0};
};

} // namespace

bool read_dwarf_frame(const Byte* const record, const uptr address, Frame& frame) noexcept {
    Description description{};
    if (!read_description(record, description)) return false;
    if (address < description.start || address - description.start >= description.bytes) return false;
    frame.start = description.start;
    frame.unwind = record;
    frame.catches = reads_catch_table(description.common.personality) ? description.table : nullptr;
    return true;
}

bool step_dwarf_frame(const Frame& frame, Context& context) noexcept {
    Description description{};
    if (!read_description(frame.unwind, description)) return false;
    RowReader reader{description, context.address - 1};
    if (!reader.read(description)) return false;
    const Row& row = reader.row();
    u64 frame_address = 0;
    if (row.frame_expression != nullptr) {
        if (!evaluate(row.frame_expression, context, nullptr, frame_address)) return false;
    } else {
        if (row.frame_column == no_column) return false;
        frame_address = moved(static_cast<uptr>(register_at(context, row.frame_column)), row.frame_offset);
    }
    Context caller = context;
#if defined(__aarch64__)
    bool ended = false;
#endif
    // The caller's stack pointer is the frame address unless a rule says otherwise.
    register_at(caller, stack_column) = frame_address;
    for (u32 column = 0; column < column_count; ++column) {
        const Saved& saved = row.saved[column];
        u64& target = register_at(caller, column);
        const uptr at = moved(static_cast<uptr>(frame_address), saved.rule == Rule::at_offset || saved.rule == Rule::is_offset
                                                                    ? saved.value
                                                                    : 0);
        const Byte* const expression = reinterpret_cast<const Byte*>(static_cast<uptr>(saved.value));
        u64 value = 0;
        switch (saved.rule) {
        case Rule::same: break;
        case Rule::undefined:
            if (column != return_column) break;
#if defined(__aarch64__)
            ended = true;
#else
            target = 0;
#endif
            break;
        case Rule::at_offset: target = read_at<u64>(at); break;
        case Rule::is_offset: target = at; break;
        case Rule::in_register: target = register_at(context, static_cast<u32>(saved.value)); break;
        case Rule::at_expression:
            if (!evaluate(expression, context, &frame_address, value)) return false;
            target = read_at<u64>(static_cast<uptr>(value));
            break;
        case Rule::is_expression:
            if (!evaluate(expression, context, &frame_address, value)) return false;
            target = value;
            break;
        }
    }
#if defined(__aarch64__)
    caller.x[return_column] = without_signature(caller.x[return_column]);
    caller.address = ended ? 0 : caller.x[return_column];
#endif
    context = caller;
    return true;
}

#if defined(__x86_64__)
uptr landing_stack(const Frame& frame, const Context& context) noexcept {
    Description description{};
    if (!read_description(frame.unwind, description)) return 0;
    RowReader reader{description, context.address - 1};
    if (!reader.read(description)) return 0;
    return stack_of(context) + static_cast<uptr>(reader.row().pushed);
}
#endif

} // namespace stxlib::exceptions

#endif
