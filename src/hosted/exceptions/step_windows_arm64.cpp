// Leaving a frame on Windows arm64: its prologue's effects undone from the
// unwind codes (Microsoft Learn, "ARM64 exception handling", "Unwind codes"
// and "Packed unwind data"). Codes are listed in the order they are undone.
//
// The prologue and epilogue forms of the format are for an address in the
// middle of either. A walk of ours only holds return addresses, which are
// in neither, so every code of the prologue applies.

#include "hosted/exceptions/windows_entries.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_M_ARM64)

#include "hosted/exceptions/signed_return.hpp"

namespace stxlib::exceptions {

namespace {

constexpr u32 frame_pointer = 29;
constexpr u32 link = 30;

// Runs one frame's codes over a context.
class Unwinder final {
public:
    explicit Unwinder(Context& context) noexcept : context_(context) {}

    // False for a code outside the documented set.
    [[nodiscard]] bool run(const Byte* code, const Byte* const end) noexcept {
        while (code < end) {
            const u32 first = *code;
            code += 1;
            if (first == 0xe4) break;  // end
            if (first == 0xe5) continue; // end_c: this part of a split function has no prologue; its parent's codes follow
            if (first < 0xc0 || first >= 0xe0) {
                if (!run_short(first, code)) return false;
                continue;
            }
            const u32 both = first << 8 | *code;
            code += 1;
            if (!run_two_bytes(first, both)) return false;
        }
        return true;
    }

private:
    // One-byte codes, and those whose operand bytes follow a full first byte.
    [[nodiscard]] bool run_short(const u32 first, const Byte*& code) noexcept {
        if (first < 0x20) { // alloc_s
            context_.stack += static_cast<u64>(first) * 16;
        } else if (first < 0x40) { // save_r19r20_x
            load_pairs(&context_.x[19], context_.stack);
            context_.stack += static_cast<u64>(first & 31) * 8;
        } else if (first < 0x80) { // save_fplr
            load_pairs(&context_.x[frame_pointer], context_.stack + static_cast<u64>(first & 63) * 8);
        } else if (first < 0xc0) { // save_fplr_x
            load_pairs(&context_.x[frame_pointer], context_.stack);
            context_.stack += static_cast<u64>((first & 63) + 1) * 8;
        } else if (first == 0xe0) { // alloc_l
            context_.stack += static_cast<u64>(static_cast<u32>(code[0]) << 16 | static_cast<u32>(code[1]) << 8 | code[2]) * 16;
            code += 3;
        } else if (first == 0xe1) { // set_fp
            context_.stack = context_.x[frame_pointer];
        } else if (first == 0xe2) { // add_fp
            context_.stack = context_.x[frame_pointer] - static_cast<u64>(*code) * 8;
            code += 1;
        } else if (first == 0xe6) { // save_next: the pair above the next code's
            further_pairs_ += 1;
        } else if (first == 0xfc) { // pac_sign_lr
            context_.x[link] = without_signature(context_.x[link]);
        } else {
            return first == 0xe3; // nop
        }
        return true;
    }

    [[nodiscard]] bool run_two_bytes(const u32 first, const u32 both) noexcept {
        const u32 offset = both & 63;
        const uptr at_offset = context_.stack + static_cast<u64>(offset) * 8;
        const u32 integer = 19 + ((both >> 6) & 15);
        const u32 floating = (both >> 6) & 7;
        if (first < 0xc8) { // alloc_m
            context_.stack += static_cast<u64>(both & 0x7ff) * 16;
        } else if (first < 0xcc) { // save_regp
            load_pairs(&context_.x[integer], at_offset);
        } else if (first < 0xd0) { // save_regp_x
            load_pairs(&context_.x[integer], context_.stack);
            context_.stack += static_cast<u64>(offset + 1) * 8;
        } else if (first < 0xd4) { // save_reg
            context_.x[integer] = read_at<u64>(at_offset);
        } else if (first < 0xd6) { // save_reg_x
            context_.x[19 + ((both >> 5) & 15)] = read_at<u64>(context_.stack);
            context_.stack += static_cast<u64>((both & 31) + 1) * 8;
        } else if (first < 0xd8) { // save_lrpair
            context_.x[19 + 2 * floating] = read_at<u64>(at_offset);
            context_.x[link] = read_at<u64>(at_offset + 8);
        } else if (first < 0xda) { // save_fregp
            load_pairs(&context_.d[floating], at_offset);
        } else if (first < 0xdc) { // save_fregp_x
            load_pairs(&context_.d[floating], context_.stack);
            context_.stack += static_cast<u64>(offset + 1) * 8;
        } else if (first < 0xde) { // save_freg
            context_.d[floating] = read_at<u64>(at_offset);
        } else if (first == 0xde) { // save_freg_x
            context_.d[(both >> 5) & 7] = read_at<u64>(context_.stack);
            context_.stack += static_cast<u64>((both & 31) + 1) * 8;
        } else { // alloc_z: a scalable-vector frame, which our targets have none of
            return false;
        }
        return true;
    }

    // Two registers from `from`, and one more pair above for each save_next
    // that came before.
    void load_pairs(u64* registers, uptr from) noexcept {
        while (true) {
            registers[0] = read_at<u64>(from);
            registers[1] = read_at<u64>(from + 8);
            if (further_pairs_ == 0) return;
            further_pairs_ -= 1;
            registers += 2;
            from += 16;
        }
    }

    Context& context_;
    u32 further_pairs_{0};
};

// The common prologues, described by counts instead of codes.
void step_packed(const u32 data, Context& context) noexcept {
    const u32 floating_count = (data >> 13) & 7; // one fewer than are saved, when any are
    const u32 integer_count = (data >> 16) & 15;
    const u32 homes_arguments = (data >> 20) & 1;
    const u32 link_form = (data >> 21) & 3; // 1: x30 beside the integers; 2, 3: a frame record, 2 with a signed x30
    const u32 frame_bytes = ((data >> 23) & 0x1ff) * 16;
    const u32 integer_bytes = integer_count * 8 + (link_form == 1 ? 8 : 0);
    const u32 floating_bytes = floating_count == 0 ? 0 : floating_count * 8 + 8;
    const u32 saved_bytes = (integer_bytes + floating_bytes + 64 * homes_arguments + 15) / 16 * 16;
    u64 return_address = context.x[link];
    if (link_form >= 2) {
        context.stack = context.x[frame_pointer];
        return_address = read_at<u64>(context.stack + 8);
        context.x[frame_pointer] = read_at<u64>(context.stack);
    }
    context.stack += frame_bytes - saved_bytes;
    for (u32 index = 0; index < integer_count; ++index) {
        context.x[19 + index] = read_at<u64>(context.stack + static_cast<u64>(index) * 8);
    }
    if (link_form == 1) return_address = read_at<u64>(context.stack + static_cast<u64>(integer_count) * 8);
    if (floating_count != 0) {
        for (u32 index = 0; index <= floating_count; ++index) {
            context.d[index] = read_at<u64>(context.stack + integer_bytes + static_cast<u64>(index) * 8);
        }
    }
    context.stack += saved_bytes;
    context.x[link] = return_address;
}

} // namespace

bool step_out(const Module& module, const Frame& frame, Context& context) noexcept {
    static_cast<void>(module);
    if (frame.unwind == nullptr) {
        step_packed(frame.encoding, context);
    } else {
        const Arm64Record record = read_arm64_record(frame.unwind);
        Unwinder unwinder{context};
        if (!unwinder.run(record.codes, record.codes + record.code_bytes)) return false;
    }
    context.x[link] = without_signature(context.x[link]);
    context.address = context.x[link];
    return true;
}

} // namespace stxlib::exceptions

#endif
