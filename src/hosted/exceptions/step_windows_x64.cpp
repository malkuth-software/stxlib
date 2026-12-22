// Leaving a frame on Windows x64: its prologue's effects undone from the
// unwind codes (Microsoft Learn, "x64 exception handling", "Struct
// UNWIND_CODE"), through every chained entry.
//
// The format's epilogue rule, by which the system unwinds from an address
// inside one by running its instructions, is not needed. A walk of ours
// starts at a throw and holds return addresses only, and a call returns into
// a function's body: the compiler puts a nop between a call and an epilogue
// that would follow it at once. A fault inside an epilogue is the system's
// to walk, not ours.

#include "hosted/exceptions/windows_entries.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_M_X64)

namespace stxlib::exceptions {

namespace {

enum UnwindCode : u32 {
    push_nonvolatile = 0,
    allocate_large = 1,
    allocate_small = 2,
    set_frame_register = 3,
    save_nonvolatile = 4,
    save_nonvolatile_far = 5,
    epilogue = 6, // version 2's list of epilogues; it undoes nothing
    save_xmm = 8,
    save_xmm_far = 9,
};

constexpr u32 first_kept_xmm = 6;

// Undoes one entry's codes. False for a code no function of ours has: the
// machine frame of an interrupt (10), or an unassigned one.
[[nodiscard]] bool undo_codes(const Byte* const information, Context& context) noexcept {
    u64& stack = context.general[stack_register];
    const u32 count = information[2];
    const u32 frame_register = information[3] & 15u;
    const u32 frame_offset = (static_cast<u32>(information[3]) >> 4) * 16;
    const Byte* const codes = information + 4;
    // The saves are at fixed distances from the stack pointer the prologue
    // left, which the frame register, when there is one, still knows.
    const uptr fixed = frame_register != 0 ? context.general[frame_register] - frame_offset : stack;
    u32 index = 0;
    while (index < count) {
        const Byte* const code = codes + static_cast<usize>(index) * 2;
        const u32 operation = code[1] & 15u;
        const u32 operand = static_cast<u32>(code[1]) >> 4;
        const u64 next_slot = read_at<u16>(code + 2);
        const u64 next_two = read_at<u32>(code + 2);
        switch (operation) {
        case push_nonvolatile:
            context.general[operand] = read_at<u64>(stack);
            stack += 8;
            index += 1;
            break;
        case allocate_large:
            stack += operand == 0 ? next_slot * 8 : next_two;
            index += operand == 0 ? 2 : 3;
            break;
        case allocate_small:
            stack += static_cast<u64>(operand) * 8 + 8;
            index += 1;
            break;
        case set_frame_register:
            stack = fixed;
            index += 1;
            break;
        case save_nonvolatile:
            context.general[operand] = read_at<u64>(fixed + next_slot * 8);
            index += 2;
            break;
        case save_nonvolatile_far:
            context.general[operand] = read_at<u64>(fixed + next_two);
            index += 3;
            break;
        case epilogue:
            index += 1;
            break;
        case save_xmm:
            __builtin_memcpy(context.xmm[operand - first_kept_xmm], reinterpret_cast<const void*>(fixed + next_slot * 16), 16);
            index += 2;
            break;
        case save_xmm_far:
            __builtin_memcpy(context.xmm[operand - first_kept_xmm], reinterpret_cast<const void*>(fixed + next_two), 16);
            index += 3;
            break;
        default: return false;
        }
    }
    return true;
}

} // namespace

bool step_out(const Module& module, const Frame& frame, Context& context) noexcept {
    const Byte* information = frame.unwind;
    if (!undo_codes(information, context)) return false;
    while (is_chained(information)) {
        information = reinterpret_cast<const Byte*>(module.base + read_at<u32>(chained_entry(information) + 8));
        if (!undo_codes(information, context)) return false;
    }
    u64& stack = context.general[stack_register];
    context.address = read_at<u64>(stack);
    stack += 8;
    return true;
}

} // namespace stxlib::exceptions

#endif
