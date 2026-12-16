// The Microsoft floating-point control of float.h (Learn: "_control87,
// _controlfp, __control87_2", "_controlfp_s", "_statusfp, _statusfp2",
// "_clearfp"): one abstract control word over the hardware's, the same on
// both targets.
//
// The word: _MCW_EM, a set bit masks the exception; _MCW_RC, the rounding;
// _MCW_DN, denormal flushing; _MCW_PC reads _PC_53 (a double's precision;
// neither target sets another) and _MCW_IC reads _IC_PROJECTIVE (0). The
// start-up word is _CW_DEFAULT.
//
// x86_64: MXCSR carries the word (masks bits 7-12, rounding 13-14, FZ 15,
// DAZ 6; flags 0-5). The x87 control word follows the masks and rounding
// (bits 0-5 and 10-11; its precision is left alone), and the x87 status
// word's flags join MXCSR's in _statusfp and are cleared by _clearfp, so
// code that reaches the x87 sees the same state. _DN_FLUSH is FZ and DAZ,
// _DN_FLUSH_OPERANDS_SAVE_RESULTS DAZ, _DN_SAVE_OPERANDS_FLUSH_RESULTS FZ.
//
// aarch64: FPCR carries the word (trap enables IOE 8, DZE 9, OFE 10, UFE 11,
// IXE 12, IDE 15, a set bit unmasking; RMode 22-23 with 01 toward plus and
// 10 toward minus infinity; FZ 24) and FPSR the flags (IOC 0, DZC 1, OFC 2,
// UFC 3, IXC 4, IDC 7). FZ flushes operands and results alike, so every
// _DN_ value but _DN_SAVE sets it, and FZ reads back as _DN_FLUSH. A core
// may not implement trap enables; their bits then read back as zero, the
// exception masked, which the word reports.
//
// The parameter checks follow Microsoft's: _controlfp_s takes only _MCW_DN,
// _MCW_EM and _MCW_RC in mask, and on x64 _MCW_PC in a mask of _controlfp or
// _control87 is an invalid parameter; those end the process as the default
// invalid parameter handler of a release program does (libc_internal.hpp).
// _MCW_IC, and _MCW_PC on arm64, are ignored.

#include "libc_internal.hpp"

#include <errno.h>
#include <float.h>
#include <stdint.h>

namespace libc = stxlib::windows_libc;

namespace {

// The exception bits of the word, one per hardware position, in the order
// of both targets' flag and mask fields: invalid, denormal, divide by zero,
// overflow, underflow, inexact.
struct ExceptionBit final {
    unsigned int word;
    unsigned int hardware;
};

constexpr unsigned int exception_bits = _MCW_EM;
constexpr unsigned int precision_reported = _PC_53;
constexpr unsigned int settable_by_controlfp_s = _MCW_DN | _MCW_EM | _MCW_RC;

#if defined(__x86_64__)

// MXCSR (and x87) flag and mask positions: the flag at bit n, its mask at n + 7.
constexpr ExceptionBit exceptions[] = {
    {_EM_INVALID, 1u << 0}, {_EM_DENORMAL, 1u << 1}, {_EM_ZERODIVIDE, 1u << 2},
    {_EM_OVERFLOW, 1u << 3}, {_EM_UNDERFLOW, 1u << 4}, {_EM_INEXACT, 1u << 5},
};
constexpr unsigned int mxcsr_flags = 0x3Fu;
constexpr unsigned int mxcsr_mask_shift = 7u;
constexpr unsigned int mxcsr_rounding_shift = 13u;
constexpr unsigned int mxcsr_rounding = 3u << mxcsr_rounding_shift;
constexpr unsigned int mxcsr_denormals_are_zero = 1u << 6;
constexpr unsigned int mxcsr_flush_to_zero = 1u << 15;
constexpr unsigned int x87_masks = 0x3Fu;
constexpr unsigned int x87_rounding_shift = 10u;
constexpr unsigned int x87_rounding = 3u << x87_rounding_shift;
// _RC_ values are 0 to 3 at bit 8, in the hardware's order (nearest, down,
// up, toward zero) on both x87 and MXCSR.
constexpr unsigned int word_rounding_shift = 8u;

[[nodiscard]] unsigned int read_mxcsr() noexcept {
    unsigned int value = 0u;
    __asm__ volatile("stmxcsr %0" : "=m"(value));
    return value;
}

void write_mxcsr(unsigned int value) noexcept {
    __asm__ volatile("ldmxcsr %0" : : "m"(value));
}

[[nodiscard]] unsigned int read_x87_control() noexcept {
    uint16_t value = 0u;
    __asm__ volatile("fnstcw %0" : "=m"(value));
    return value;
}

void write_x87_control(unsigned int value) noexcept {
    const uint16_t narrow = static_cast<uint16_t>(value);
    __asm__ volatile("fldcw %0" : : "m"(narrow));
}

[[nodiscard]] unsigned int read_x87_status() noexcept {
    uint16_t value = 0u;
    __asm__ volatile("fnstsw %0" : "=m"(value));
    return value;
}

void clear_x87_status() noexcept {
    __asm__ volatile("fnclex");
}

[[nodiscard]] unsigned int word_from_hardware() noexcept {
    const unsigned int mxcsr = read_mxcsr();
    unsigned int word = precision_reported;
    for (const ExceptionBit& bit : exceptions) {
        if ((mxcsr & (bit.hardware << mxcsr_mask_shift)) != 0u) word |= bit.word;
    }
    word |= ((mxcsr & mxcsr_rounding) >> mxcsr_rounding_shift) << word_rounding_shift;
    const bool zero_operands = (mxcsr & mxcsr_denormals_are_zero) != 0u;
    const bool zero_results = (mxcsr & mxcsr_flush_to_zero) != 0u;
    if (zero_operands && zero_results) {
        word |= _DN_FLUSH;
    } else if (zero_operands) {
        word |= _DN_FLUSH_OPERANDS_SAVE_RESULTS;
    } else if (zero_results) {
        word |= _DN_SAVE_OPERANDS_FLUSH_RESULTS;
    }
    return word;
}

void write_word(unsigned int word) noexcept {
    unsigned int masks = 0u;
    for (const ExceptionBit& bit : exceptions) {
        if ((word & bit.word) != 0u) masks |= bit.hardware;
    }
    const unsigned int rounding = ((word & _MCW_RC) >> word_rounding_shift) & 3u;
    const unsigned int denormals = word & _MCW_DN;
    unsigned int mxcsr = read_mxcsr();
    mxcsr &= ~((x87_masks << mxcsr_mask_shift) | mxcsr_rounding | mxcsr_denormals_are_zero | mxcsr_flush_to_zero);
    mxcsr |= masks << mxcsr_mask_shift;
    mxcsr |= rounding << mxcsr_rounding_shift;
    if (denormals == _DN_FLUSH || denormals == _DN_FLUSH_OPERANDS_SAVE_RESULTS) mxcsr |= mxcsr_denormals_are_zero;
    if (denormals == _DN_FLUSH || denormals == _DN_SAVE_OPERANDS_FLUSH_RESULTS) mxcsr |= mxcsr_flush_to_zero;
    write_mxcsr(mxcsr);
    unsigned int x87 = read_x87_control();
    x87 &= ~(x87_masks | x87_rounding);
    x87 |= masks | (rounding << x87_rounding_shift);
    write_x87_control(x87);
}

[[nodiscard]] unsigned int hardware_flags() noexcept {
    const unsigned int flags = (read_mxcsr() & mxcsr_flags) | (read_x87_status() & mxcsr_flags);
    return flags;
}

void clear_hardware_flags() noexcept {
    write_mxcsr(read_mxcsr() & ~mxcsr_flags);
    clear_x87_status();
}

[[nodiscard]] unsigned int sanitized_mask(unsigned int mask) noexcept {
    // x64 has no precision control: asking for it is an invalid parameter.
    if ((mask & _MCW_PC) != 0u) libc::invalid_parameter();
    return mask & ~_MCW_IC;
}

#elif defined(__aarch64__)

// FPCR trap enables and FPSR flags, in word order.
struct ArmExceptionBit final {
    unsigned int word;
    uint64_t enable;
    uint64_t flag;
};

constexpr ArmExceptionBit arm_exceptions[] = {
    {_EM_INVALID, uint64_t{1} << 8, uint64_t{1} << 0},    {_EM_DENORMAL, uint64_t{1} << 15, uint64_t{1} << 7},
    {_EM_ZERODIVIDE, uint64_t{1} << 9, uint64_t{1} << 1}, {_EM_OVERFLOW, uint64_t{1} << 10, uint64_t{1} << 2},
    {_EM_UNDERFLOW, uint64_t{1} << 11, uint64_t{1} << 3}, {_EM_INEXACT, uint64_t{1} << 12, uint64_t{1} << 4},
};
constexpr uint64_t fpcr_rounding_shift = 22u;
constexpr uint64_t fpcr_rounding = uint64_t{3} << fpcr_rounding_shift;
constexpr uint64_t fpcr_flush_to_zero = uint64_t{1} << 24;
constexpr uint64_t fpsr_flags = 0x9Fu;
// RMode: 0 nearest, 1 toward plus, 2 toward minus, 3 toward zero.
constexpr uint64_t rmode_nearest = 0u;
constexpr uint64_t rmode_up = 1u;
constexpr uint64_t rmode_down = 2u;
constexpr uint64_t rmode_zero = 3u;

[[nodiscard]] uint64_t read_fpcr() noexcept {
    uint64_t value = 0u;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    return value;
}

void write_fpcr(uint64_t value) noexcept {
    __asm__ volatile("msr fpcr, %0" : : "r"(value));
}

[[nodiscard]] uint64_t read_fpsr() noexcept {
    uint64_t value = 0u;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    return value;
}

void write_fpsr(uint64_t value) noexcept {
    __asm__ volatile("msr fpsr, %0" : : "r"(value));
}

[[nodiscard]] unsigned int word_from_hardware() noexcept {
    const uint64_t fpcr = read_fpcr();
    unsigned int word = precision_reported;
    for (const ArmExceptionBit& bit : arm_exceptions) {
        if ((fpcr & bit.enable) == 0u) word |= bit.word;
    }
    const uint64_t rmode = (fpcr & fpcr_rounding) >> fpcr_rounding_shift;
    if (rmode == rmode_up) {
        word |= _RC_UP;
    } else if (rmode == rmode_down) {
        word |= _RC_DOWN;
    } else if (rmode == rmode_zero) {
        word |= _RC_CHOP;
    }
    if ((fpcr & fpcr_flush_to_zero) != 0u) word |= _DN_FLUSH;
    return word;
}

void write_word(unsigned int word) noexcept {
    uint64_t fpcr = read_fpcr();
    for (const ArmExceptionBit& bit : arm_exceptions) {
        fpcr &= ~bit.enable;
        if ((word & bit.word) == 0u) fpcr |= bit.enable;
    }
    const unsigned int rounding = word & _MCW_RC;
    uint64_t rmode = rmode_nearest;
    if (rounding == _RC_UP) {
        rmode = rmode_up;
    } else if (rounding == _RC_DOWN) {
        rmode = rmode_down;
    } else if (rounding == _RC_CHOP) {
        rmode = rmode_zero;
    }
    fpcr = (fpcr & ~fpcr_rounding) | (rmode << fpcr_rounding_shift);
    fpcr &= ~fpcr_flush_to_zero;
    if ((word & _MCW_DN) != _DN_SAVE) fpcr |= fpcr_flush_to_zero;
    write_fpcr(fpcr);
}

[[nodiscard]] unsigned int hardware_flags() noexcept {
    const uint64_t fpsr = read_fpsr();
    unsigned int flags = 0u;
    for (const ArmExceptionBit& bit : arm_exceptions) {
        if ((fpsr & bit.flag) != 0u) flags |= bit.word;
    }
    return flags;
}

void clear_hardware_flags() noexcept {
    write_fpsr(read_fpsr() & ~fpsr_flags);
}

[[nodiscard]] unsigned int sanitized_mask(unsigned int mask) noexcept {
    // arm64 has neither precision nor infinity control: both are ignored.
    return mask & ~(_MCW_PC | _MCW_IC);
}

#else
#error "float_control.cpp: the target must be x86_64 or aarch64"
#endif

#if defined(__x86_64__)
// The status bits from MXCSR and x87 flags (both in exception order).
[[nodiscard]] unsigned int status_word() noexcept {
    const unsigned int flags = hardware_flags();
    unsigned int status = 0u;
    for (const ExceptionBit& bit : exceptions) {
        if ((flags & bit.hardware) != 0u) status |= bit.word;
    }
    return status;
}
#else
[[nodiscard]] unsigned int status_word() noexcept {
    return hardware_flags();
}
#endif

// The common step: the word after (current & ~mask) | (new_value & mask),
// written only when mask changes something.
[[nodiscard]] unsigned int change_word(unsigned int new_value, unsigned int mask) noexcept {
    const unsigned int current = word_from_hardware();
    if ((mask & (_MCW_DN | exception_bits | _MCW_RC)) == 0u) return current;
    const unsigned int changed = (current & ~mask) | (new_value & mask);
    write_word(changed);
    const unsigned int result = word_from_hardware();
    return result;
}

}  // namespace

extern "C" {

unsigned int __cdecl _control87(const unsigned int new_value, const unsigned int mask) {
    return change_word(new_value, sanitized_mask(mask));
}

unsigned int __cdecl _controlfp(const unsigned int new_value, const unsigned int mask) {
    return change_word(new_value, sanitized_mask(mask) & ~_EM_DENORMAL);
}

errno_t __cdecl _controlfp_s(unsigned int* const current, const unsigned int new_value, const unsigned int mask) {
    if ((mask & ~settable_by_controlfp_s) != 0u) {
        libc::invalid_parameter();
    }
    const unsigned int word = change_word(new_value, mask & ~_EM_DENORMAL);
    if (current != nullptr) *current = word;
    return 0;
}

unsigned int __cdecl _statusfp(void) {
    return status_word();
}

unsigned int __cdecl _clearfp(void) {
    const unsigned int status = status_word();
    clear_hardware_flags();
    return status;
}

}  // extern "C"
