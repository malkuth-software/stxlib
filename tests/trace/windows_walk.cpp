// Windows only, without the C runtime: a traced program gives the same
// answer, and at every entry and every leave Windows itself can walk the
// stack from inside the bookkeeping to the program's entry point.

#include "hosted/trace/engine.hpp"

using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using namespace stxlib::trace;

extern "C" {
u32 stx_trace_word = 0;
int _fltused = 0;
__declspec(dllimport) void RtlCaptureContext(void* context);
__declspec(dllimport) void* RtlLookupFunctionEntry(u64 address, u64* base, void* history);
__declspec(dllimport) void* RtlVirtualUnwind(u32 kind, u64 base, u64 address, void* entry, void* context, void** data, u64* frame, void* pointers);
__declspec(dllimport) void* VirtualAlloc(void* address, usize bytes, u32 kind, u32 access);
__declspec(dllimport) void* GetStdHandle(u32 which);
__declspec(dllimport) int WriteFile(void* file, const void* bytes, u32 count, u32* written, void* overlapped);
[[noreturn]] __declspec(dllimport) void ExitProcess(u32 code);
void stxlib_trace_entered(u64 body, stxlib::uptr stack) noexcept;
void stxlib_trace_left(stxlib::uptr stack) noexcept;
void stxlib_trace_left_frame(stxlib::uptr stack) noexcept;
void start();
#pragma function(memset)
void* memset(void* target, int value, usize count) {
    volatile char* bytes = static_cast<volatile char*>(target);
    for (usize index = 0; index < count; ++index) bytes[index] = static_cast<char>(value);
    return target;
}
}

namespace stxlib::trace {
namespace { constinit Trace trace{}; void* place = nullptr; }
Trace& program_trace() noexcept { return trace; }
void*& thread_place() noexcept { return place; }
}

#define UNTRACED [[clang::stx_untraced]]
#define APART [[gnu::noinline]]

namespace {

volatile u64 turns = 3;
u64 walks = 0;
u64 broken = 0;
u64 expected = 0;      // the depth of the innermost traced function, or 0
void* start_return = nullptr;

UNTRACED void say(const char* text) {
    u32 count = 0;
    while (text[count] != 0) ++count;
    u32 written = 0;
    WriteFile(GetStdHandle(static_cast<u32>(-11)), text, count, &written, nullptr);
}
UNTRACED void say(const char* text, u64 value) {
    char digits[24];
    usize at = 23;
    digits[at] = 0;
    do { digits[--at] = static_cast<char>('0' + value % 10); value /= 10; } while (value != 0);
    say(text); say(&digits[at]); say("\r\n");
}

APART u64 leaf(const u64* values, u64 count) {
    u64 sum = 0;
    for (u64 index = 0; index < count; ++index) sum = sum * 31 + values[index % 4];
    return sum;
}
APART u64 deep(u64 depth, double weight, u64 a, u64 b, u64 c, u64 d) {
    u64 values[4] = {depth, a, b, c + d};
    u64 sum = static_cast<u64>(weight * 2);
    for (u64 turn = 0; turn < turns; ++turn) sum += leaf(values, turn + 2);
    if (depth == 0) return sum;
    return sum + deep(depth - 1, weight + 1, b, c, d, a) * 3;
}
APART u64 framed(u64 count) {
    char* const block = static_cast<char*>(__builtin_alloca(count * 16));
    for (u64 index = 0; index < count * 16; ++index) block[index] = static_cast<char>(index * 7);
    u64 sum = 0;
    for (u64 index = 0; index < count * 16; ++index) sum += static_cast<unsigned char>(block[index]);
    const u64 values[4] = {sum, 2, 3, 4};
    return sum + leaf(values, count);
}
APART u64 large(u64 seed) {
    volatile char page[20000];
    for (u64 index = 0; index < 20000; index += 100) page[index] = static_cast<char>(seed + index);
    const u64 values[4] = {static_cast<u64>(page[300]), 2, 3, 4};
    return leaf(values, 9) + static_cast<u64>(page[19900] & 15);
}
APART u64 odd(u64 count, u64 value);
APART u64 even(u64 count, u64 value) {
    const u64 values[4] = {value, count, 3, 4};
    for (u64 turn = 0; turn < turns; ++turn) value ^= leaf(values, turn + 1) << 7;
    if (count == 0) return value;
    [[clang::musttail]] return odd(count - 1, value);
}
APART u64 odd(u64 count, u64 value) {
    for (u64 turn = 0; turn < turns; ++turn) value ^= value >> 9 | turn;
    if (count == 0) return value;
    [[clang::musttail]] return even(count - 1, value);
}

UNTRACED APART u64 all() {
    u64 sum = deep(9, 1.5, 1, 2, 3, 4);
    sum = sum * 131 + framed(5);
    sum = sum * 131 + large(3);
    sum = sum * 131 + even(21, 77);
    return sum;
}

// Windows' functions may change the vector registers, which the engine never
// touches, so the hook below keeps them.
#if defined(_M_ARM64)
struct alignas(16) Vectors final { char bytes[128]; };
#define KEEP(at) __asm__ volatile("stp q0, q1, [%0]\n stp q2, q3, [%0, #32]\n stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]" : : "r"(&(at)) : "memory")
#define GIVE_BACK(at) __asm__ volatile("ldp q0, q1, [%0]\n ldp q2, q3, [%0, #32]\n ldp q4, q5, [%0, #64]\n ldp q6, q7, [%0, #96]" : : "r"(&(at)) : "memory")
#else
struct alignas(16) Vectors final { char bytes[512]; };
#define KEEP(at) __asm__ volatile("fxsave64 %0" : "=m"(at))
#define GIVE_BACK(at) __asm__ volatile("fxrstor64 %0" : : "m"(at))
#endif

// The walk must come to `start`, whose caller is Windows.
UNTRACED void walk() {
    // CONTEXT, by the offsets of its address and stack registers.
#if defined(_M_ARM64)
    constexpr usize address_at = 0x108 / 8;
    constexpr usize stack_at = 0x100 / 8;
#else
    constexpr usize address_at = 0xF8 / 8;
    constexpr usize stack_at = 0x98 / 8;
#endif
    alignas(16) u64 context[1232 / 8];
    RtlCaptureContext(context);
    u64 frames[62];
    unsigned count = 0;
    while (count < 62 && context[address_at] != 0) {
        const u64 address = context[address_at];
        frames[count++] = address;
        u64 base = 0;
        void* const entry = RtlLookupFunctionEntry(address, &base, nullptr);
        if (entry == nullptr) {
#if defined(_M_ARM64)
            context[address_at] = context[0xF8 / 8];
            if (context[address_at] == address) break;
#else
            context[address_at] = *reinterpret_cast<const u64*>(context[stack_at]);
            context[stack_at] += 8;
#endif
            continue;
        }
        void* data = nullptr;
        u64 frame = 0;
        RtlVirtualUnwind(0, base, address, entry, context, &data, &frame, nullptr);
    }
    const u64 first = reinterpret_cast<u64>(&start);
    bool reached = false;
    for (unsigned index = 0; index < count; ++index) {
        const u64 address = frames[index];
        if (address >= first && address < first + 4096 && index + 1 < count) reached = true;
    }
    ++walks;
    if (!reached && broken++ == 0) {
        say("first broken walk, frames ", count);
        for (unsigned index = 0; index < count; ++index) say("  from start ", frames[index] - first);
    }
}

} // namespace

extern "C" {
#define CHECKED(call) \
    Vectors vectors; \
    KEEP(vectors); \
    call; \
    walk(); \
    GIVE_BACK(vectors)
UNTRACED void checked_entered(u64 body, stxlib::uptr stack) noexcept { CHECKED(stxlib_trace_entered(body, stack)); }
UNTRACED void checked_left(stxlib::uptr stack) noexcept { CHECKED(stxlib_trace_left(stack)); }
UNTRACED void checked_left_frame(stxlib::uptr stack) noexcept { CHECKED(stxlib_trace_left_frame(stack)); }

UNTRACED void start() {
    walk();
    if (broken != 0) say("Windows cannot walk this program at all\r\n");
    walks = 0;
    broken = 0;
    const u64 off = all();
    trace.threads = static_cast<ThreadTrace*>(VirtualAlloc(nullptr, sizeof(ThreadTrace) * thread_capacity, 0x3000, 4));
    trace.call_limit = 100000;
    stx_trace_word = 1;
    const u64 on = all();
    stx_trace_word = 0;
    const ThreadTrace& thread = trace.threads[0];
    u64 entered = 0;
    u64 returned = 0;
    u64 abandoned = 0;
    for (u64 index = 0; index < thread.written; ++index) {
        const EventKind kind = static_cast<EventKind>(thread.events[index].subject_and_kind >> 56);
        entered += kind == EventKind::entered ? 1 : 0;
        returned += kind == EventKind::returned ? 1 : 0;
        abandoned += kind == EventKind::abandoned ? 1 : 0;
    }
    say("answer ", off);
    say("entered ", entered);
    say("returned ", returned);
    say("abandoned ", abandoned);
    say("open ", thread.open_count);
    say("walks ", walks);
    say("broken ", broken);
    const bool good = off == on && entered != 0 && returned == entered && abandoned == 0 && broken == 0 && walks == entered * 2;
    say(good ? "ok\r\n" : "FAILED\r\n");
    ExitProcess(good ? 0 : 1);
}
}
