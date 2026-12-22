// What a traced program must still do, and what its trace must say. Built
// with -fstx-trace; every function under test has a loop, so the pass takes
// it. Each case runs with tracing off and then on, and must give the same
// answer both times; then the events are checked for pairing.

#include "hosted/trace/engine.hpp"

#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>

using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using namespace stxlib::trace;

extern "C" u32 stx_trace_word;

#define UNTRACED [[clang::stx_untraced]]
#define APART [[gnu::noinline]]

namespace {

volatile u64 turns = 3;

struct Wide final { u64 parts[6]; };
typedef float Vector __attribute__((vector_size(16)));

APART u64 leaf(u64 value) {
    for (u64 turn = 0; turn < turns; ++turn) value = value * 31 + turn;
    return value;
}

// Arguments in registers and on the stack, a result through memory.
APART Wide wide(int a, double b, Vector c, u64 d, u64 e, u64 f, u64 g, u64 h, u64 i, double j, float k, u64 l) {
    Wide result{};
    for (u64 turn = 0; turn < turns; ++turn) {
        result.parts[0] += static_cast<u64>(a) + leaf(d);
        result.parts[1] += static_cast<u64>(b * 4) + e;
        result.parts[2] += static_cast<u64>(c[0] + c[1] + c[2] + c[3]) + f;
        result.parts[3] += g * h;
        result.parts[4] += i + static_cast<u64>(j);
        result.parts[5] += l + static_cast<u64>(k);
    }
    return result;
}

APART Vector vectors(Vector a, Vector b, double* out) {
    for (u64 turn = 0; turn < turns; ++turn) a = a * b + a;
    *out = static_cast<double>(leaf(5) & 7);
    return a;
}

APART u64 variadic(int count, ...) {
    __builtin_va_list list;
    __builtin_va_start(list, count);
    u64 sum = 0;
    for (int index = 0; index < count; ++index) {
        sum = sum * 7 + ((index & 1) != 0 ? static_cast<u64>(__builtin_va_arg(list, double)) : __builtin_va_arg(list, u64));
    }
    __builtin_va_end(list);
    return sum;
}

APART u64 thrower(u64 depth) {
    u64 sum = 0;
    for (u64 turn = 0; turn < turns; ++turn) sum += turn;
    if (depth == 0) throw std::runtime_error("deep");
    return sum + thrower(depth - 1) * 3;
}

APART u64 catcher() {
    u64 caught = 0;
    for (u64 turn = 0; turn < turns; ++turn) {
        try {
            caught += thrower(turn + 2);
        } catch (const std::runtime_error&) {
            caught += leaf(turn);
        }
    }
    return caught;
}

std::jmp_buf target;
APART u64 jumper(u64 depth) {
    for (u64 turn = 0; turn < turns; ++turn) depth += turn & 1;
    if (depth > 9) std::longjmp(target, 7);
    return jumper(depth + 1) + 1;
}
APART u64 jumped() {
    volatile u64 sum = 0;
    for (u64 turn = 0; turn < turns; ++turn) {
        if (setjmp(target) == 0) sum = sum + jumper(0);
        else sum = sum + leaf(turn);
    }
    return sum;
}

APART u64 odd(u64 count, u64 value);
APART u64 even(u64 count, u64 value) {
    for (u64 turn = 0; turn < turns; ++turn) value ^= value << 7 | turn;
    if (count == 0) return value;
    [[clang::musttail]] return odd(count - 1, value);
}
APART u64 odd(u64 count, u64 value) {
    for (u64 turn = 0; turn < turns; ++turn) value ^= value >> 9 | turn;
    if (count == 0) return value;
    [[clang::musttail]] return even(count - 1, value);
}
using Tail = u64 (*)(u64, u64);
Tail volatile tail = &odd;
APART u64 indirect_tail(u64 count, u64 value) {
    for (u64 turn = 0; turn < turns; ++turn) value += turn;
    const Tail next = tail;
    [[clang::musttail]] return next(count, value);
}

APART u64 deep(u64 depth) {
    u64 sum = 0;
    for (u64 turn = 0; turn < turns; ++turn) sum += depth ^ turn;
    if (depth == 0) return sum;
    return sum + deep(depth - 1);
}

APART u64 with_frame(u64 count) {
    char* const block = static_cast<char*>(__builtin_alloca(count * 16));
    for (u64 index = 0; index < count * 16; ++index) block[index] = static_cast<char>(leaf(index));
    u64 sum = 0;
    for (u64 index = 0; index < count * 16; ++index) sum += static_cast<unsigned char>(block[index]);
    return sum;
}

UNTRACED APART u64 all() {
    u64 sum = leaf(3);
    const Wide result = wide(-3, 2.5, Vector{1, 2, 3, 4}, 5, 6, 7, 8, 9, 10, 11.0, 12.0F, 13);
    for (const u64 part : result.parts) sum = sum * 131 + part;
    double out = 0;
    const Vector vector = vectors(Vector{1, 2, 3, 4}, Vector{4, 3, 2, 1}, &out);
    for (int lane = 0; lane < 4; ++lane) sum = sum * 131 + static_cast<u64>(vector[lane]);
    sum = sum * 131 + static_cast<u64>(out);
    sum = sum * 131 + variadic(9, 1ULL, 2.0, 3ULL, 4.0, 5ULL, 6.0, 7ULL, 8.0, 9ULL);
    sum = sum * 131 + catcher();
    sum = sum * 131 + jumped();
    sum = sum * 131 + even(41, 77);
    sum = sum * 131 + indirect_tail(6, 9);
    sum = sum * 131 + deep(3000);
    sum = sum * 131 + with_frame(5);
    return sum;
}

int failures = 0;
UNTRACED void check(const bool holds, const char* const what) {
    if (holds) return;
    ++failures;
    std::printf("FAILED %s\n", what);
}

// Every entry has one end, in stack order; returns the entries of `body`'s
// function, told by a body no more than 64 bytes past its start.
struct Seen final { u64 entered; u64 returned; u64 abandoned; u64 open; };
UNTRACED Seen read(const ThreadTrace& thread, const void* const function) {
    static thread_local u64 stack[65536];
    usize depth = 0;
    Seen seen{};
    const u64 start = reinterpret_cast<u64>(function);
    const u64 count = thread.written;
    check(count <= event_capacity, "the test's events fit");
    u64 last = 0;
    for (u64 index = 0; index < count; ++index) {
        const Event& event = thread.events[index];
        const u64 subject = event.subject_and_kind & ((1ULL << 56) - 1);
        const EventKind kind = static_cast<EventKind>(event.subject_and_kind >> 56);
        check(event.ticks >= last, "time does not go back");
        last = event.ticks;
        const bool ours = subject >= start && subject - start <= 64;
        if (kind == EventKind::entered) {
            stack[depth++] = subject;
            seen.entered += ours ? 1 : 0;
        } else if (kind == EventKind::returned || kind == EventKind::abandoned) {
            check(depth != 0 && stack[depth - 1] == subject, "an end matches the innermost entry");
            if (depth != 0) --depth;
            if (ours) (kind == EventKind::returned ? seen.returned : seen.abandoned) += 1;
        }
    }
    seen.open = depth;
    return seen;
}

} // namespace

UNTRACED int main() {
    const u64 off = all();
    Trace& trace = program_trace();
    trace.threads = static_cast<ThreadTrace*>(std::calloc(thread_capacity, sizeof(ThreadTrace)));
    trace.call_limit = 100000;
    stx_trace_word = 1;
    const u64 on = all();
    u64 other = 0;
    std::thread([&]() { other = all(); }).join();
    stx_trace_word = 0;
    check(off == on, "tracing changes no answer");
    check(off == other, "tracing changes no answer on another thread");
    std::printf("answer %llx\n", static_cast<unsigned long long>(off));
    for (usize index = 0; index < 2; ++index) {
        const ThreadTrace& thread = trace.threads[index];
        const Seen thrown = read(thread, reinterpret_cast<const void*>(&thrower));
        std::printf("thrower entered %llu returned %llu abandoned %llu open %llu\n", (unsigned long long)thrown.entered,
                    (unsigned long long)thrown.returned, (unsigned long long)thrown.abandoned, (unsigned long long)thrown.open);
        check(thrown.entered == 12 && thrown.returned == 0 && thrown.abandoned == 12, "an exception ends what it leaves");
        check(thrown.open == 0, "nothing stays open");
        const Seen wides = read(thread, reinterpret_cast<const void*>(&wide));
        check(wides.entered == 1 && wides.returned == 1, "a call is one entry and one return");
        const Seen tails = read(thread, reinterpret_cast<const void*>(&even));
        check(tails.entered == 24 && tails.returned + tails.abandoned == 24, "a tail call ends its caller");
        const Seen jumps = read(thread, reinterpret_cast<const void*>(&jumper));
        check(jumps.entered != 0 && jumps.abandoned == jumps.entered, "longjmp ends what it leaves");
        std::printf("even returned %llu of %llu; events %llu; too deep %llu\n", (unsigned long long)tails.returned,
                    (unsigned long long)tails.entered, (unsigned long long)thread.written, (unsigned long long)thread.too_deep);
    }
    std::printf(failures == 0 ? "ok\n" : "%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
