// float.h's control word against the hardware, compared with Microsoft's
// library: the word _controlfp(0, 0) reads at start-up, each rounding mode
// set through _controlfp_s with the word it reports, fegetround's view of it
// and a quotient rounded under it, each denormal mode with a halved DBL_MIN,
// _controlfp's refusal to change _EM_DENORMAL, and the status bits two
// operations raise, read by _statusfp and cleared by _clearfp. No exception
// is ever unmasked. The class: the abstract word and the registers it stands
// for (MXCSR and the x87 word, or FPCR and FPSR) disagreeing in a field, a
// bit order or a direction.

#include "case_support.hpp"

#include <fenv.h>
#include <float.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr unsigned int shown = _MCW_DN | _MCW_EM | _MCW_RC | _MCW_PC | _MCW_IC;

uint64_t bits_of(const double value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

// Kept out of the compiler's reach, so the hardware does the arithmetic.
volatile double one = 1.0;
volatile double three = 3.0;
volatile double zero = 0.0;
volatile double tenth = 0.1;
volatile double fifth = 0.2;
volatile double smallest_normal = DBL_MIN;

struct Rounding final {
    const char* name;
    unsigned int mode;
};

struct Denormals final {
    const char* name;
    unsigned int mode;
};

}  // namespace

int main() {
    SAYF("start-up word %08x", _controlfp(0, 0) & shown);
    SAYF("start-up word through _control87 %08x", _control87(0, 0) & shown);
    // The call comes first: printf's arguments are evaluated in no set
    // order, so a read of `word` beside the call may see it unwritten.
    unsigned int word = 0;
    const errno_t read = _controlfp_s(&word, 0, 0);
    SAYF("_controlfp_s read %d %08x", read, word & shown);
    unsigned int masked_read = 0;
    const errno_t masked = _controlfp_s(&masked_read, _RC_CHOP, 0);
    SAYF("_controlfp_s mask 0 changes nothing %d %08x now %08x", masked, masked_read & shown, _controlfp(0, 0) & shown);
    SAYF("_controlfp_s null current %d", _controlfp_s(nullptr, 0, 0));

    const Rounding roundings[] = {{"near", _RC_NEAR}, {"down", _RC_DOWN}, {"up", _RC_UP}, {"chop", _RC_CHOP}};
    for (const Rounding& rounding : roundings) {
        const errno_t result = _controlfp_s(&word, rounding.mode, _MCW_RC);
        const double minus_third = -(one / three);
        SAYF("round %s: %d %08x fegetround %d third %016llx minus third %016llx", rounding.name, result,
             word & shown, fegetround(), static_cast<unsigned long long>(bits_of(one / three)),
             static_cast<unsigned long long>(bits_of(minus_third)));
    }
    static_cast<void>(_controlfp_s(&word, _RC_NEAR, _MCW_RC));

    const Denormals denormals[] = {{"flush", _DN_FLUSH},
                                   {"flush operands", _DN_FLUSH_OPERANDS_SAVE_RESULTS},
                                   {"flush results", _DN_SAVE_OPERANDS_FLUSH_RESULTS},
                                   {"save", _DN_SAVE}};
    for (const Denormals& denormal : denormals) {
        const errno_t result = _controlfp_s(&word, denormal.mode, _MCW_DN);
        const double half = smallest_normal * 0.5;
        SAYF("denormals %s: %d %08x half DBL_MIN %016llx", denormal.name, result, word & shown,
             static_cast<unsigned long long>(bits_of(half)));
    }

    // _controlfp leaves _EM_DENORMAL as it is, whatever it is asked.
    SAYF("controlfp keeps denormal mask %08x", _controlfp(0, _EM_DENORMAL) & shown);

    static_cast<void>(_clearfp());
    SAYF("status clear %08x", _statusfp());
    const double infinity = one / zero;
    SAYF("after 1/0 (%016llx) status %08x", static_cast<unsigned long long>(bits_of(infinity)), _statusfp());
    const double sum = tenth + fifth;
    SAYF("after 0.1 + 0.2 (%016llx) clearfp %08x", static_cast<unsigned long long>(bits_of(sum)), _clearfp());
    SAYF("status after clearfp %08x", _statusfp());

    SAYF("restore %d", _controlfp_s(&word, _CW_DEFAULT, _MCW_DN | _MCW_EM | _MCW_RC));
    SAYF("restored word %08x", word & shown);
    return 0;
}
