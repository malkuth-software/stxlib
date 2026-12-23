// Exceptions, one program for every platform and every C++ runtime: what
// `all` prints is conformance.expected everywhere, on STXlib's own runtime
// (src/hosted/exceptions) and on the toolchain's. The other modes
// (modes.txt) end the process, with a report on STXlib's runtime.
//
// Each section covers a class of failure: matching a handler, restoring the
// registers a call preserves, running each cleanup once and in order,
// lifetimes and counts, the current exception seen from called functions,
// frames of every shape, frames that are not ours, and threads.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#define STXLIB_TEST_NOINLINE __attribute__((noinline))

namespace exception_conformance {

int made = 0;
int copied = 0;
int gone = 0;

struct Base {
    int code;
    explicit Base(const int from) : code(from) { ++made; }
    Base(const Base& other) : code(other.code) { ++copied; }
    Base& operator=(const Base&) = delete;
    virtual ~Base() { ++gone; }
    [[nodiscard]] virtual int kind() const { return 1; }
};
struct Other {
    int tag = 77;
    Other() = default;
    Other(const Other&) = default;
    Other& operator=(const Other&) = delete;
    virtual ~Other() = default;
    [[nodiscard]] virtual int side() const { return tag; }
};
struct Both : Other, Base {
    explicit Both(const int from) : Base(from) {}
    [[nodiscard]] int kind() const override { return 2; }
    [[nodiscard]] int side() const override { return 78; }
};
struct Root {
    int root = 5;
    Root() = default;
    Root(const Root&) = default;
    Root& operator=(const Root&) = delete;
    virtual ~Root() = default;
};
struct Left : virtual Root {
    int left = 6;
};
struct Right : virtual Root {
    int right = 7;
};
struct Diamond : Left, Right {
    int diamond = 8;
};
struct FirstBase : Base {
    FirstBase() : Base(1) {}
};
struct SecondBase : Base {
    SecondBase() : Base(2) {}
};
struct Ambiguous : FirstBase, SecondBase {};
struct Hidden : private Base {
    Hidden() : Base(3) {}
};
enum class Colour { red = 4 };
struct Big {
    char bytes[600];
};

} // namespace exception_conformance

namespace {

using namespace exception_conformance;
using Thrower = void (*)();

volatile int zero = 0;

template <class... Values>
void line(const char* const name, const Values... values) {
    std::printf("%s", name);
    (static_cast<void>(std::printf(" %lld", static_cast<long long>(values))), ...);
    std::printf("\n");
    std::fflush(stdout);
}

// Each guard destroyed adds its digit, so the order shows.
long long guards = 0;
struct Guard {
    int digit;
    explicit Guard(const int from) : digit(from) {}
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard() { guards = guards * 10 + digit; }
};

STXLIB_TEST_NOINLINE void deep(const int depth, const Thrower thrower) {
    volatile int pad[8];
    pad[depth & 7] = depth;
    if (depth == 0) {
        thrower();
        return;
    }
    deep(depth - 1, thrower);
    pad[(depth + 1) & 7] = depth; // the call above is no tail call
}

void throw_both() { throw Both(41); }
void throw_int() { throw 42; }
void throw_diamond() { throw Diamond(); }
void throw_pointer() {
    static Both object(9);
    throw &object;
}
void throw_null() { throw static_cast<Both*>(nullptr); }
void throw_text() {
    static const char text[] = "text";
    throw static_cast<const char*>(text);
}
void throw_enum() { throw Colour::red; }
void throw_ambiguous() { throw Ambiguous(); }
void throw_hidden() { throw Hidden(); }
void throw_big() {
    Big object{};
    object.bytes[599] = 11;
    throw object;
}
void throw_nothing() {}
void throw_current() { throw; }

// --- which handler --------------------------------------------------------------------

STXLIB_TEST_NOINLINE int which(const Thrower thrower) {
    try {
        deep(3, thrower);
    } catch (const char* const text) {
        return 1000 + text[0];
    } catch (char*) {
        return 1;
    } catch (const int value) {
        return 2000 + value;
    } catch (const Colour colour) {
        return 3000 + static_cast<int>(colour);
    } catch (const Other& other) {
        return 4000 + other.side();
    } catch (const Base* const base) {
        return base == nullptr ? 5000 : 5000 + (*base).code + (*base).kind() * 100;
    } catch (const Root& root) {
        return 6000 + root.root;
    } catch (const Base&) {
        return 7000;
    } catch (const Big& big) {
        return 8000 + big.bytes[599];
    } catch (...) {
        return 9000;
    }
    return 0;
}

// --- registers ------------------------------------------------------------------------

[[nodiscard]] double real(const long long value) { return static_cast<double>(value); }

// Values that must survive a throw in the registers a call preserves.
STXLIB_TEST_NOINLINE double keep_registers(const int seed) {
    long long a = seed * 3 + zero, b = a * 5, c = b ^ 77, d = c + a, e = d * 7;
    long long f = e - b, g = f ^ c, h = g + 9, i = h * 3, j = i - 1;
    double p = real(a) * 0.5, q = real(b) * 0.25, r = real(c) * 1.5, s = real(d) * 0.125;
    double t = real(e) * 2.0, u = real(f) * 0.75, v = real(g) * 3.0, w = real(h) * 0.5;
    for (int round = 0; round < 4; ++round) {
        try {
            deep(round, round % 2 != 0 ? throw_int : throw_both);
        } catch (const int value) {
            a += value;
        } catch (const Base& base) {
            b += base.code;
        }
        p += q;
        q += r;
        r += s;
        s += t;
        t += u;
        u += v;
        v += w;
        w += p;
        c += d;
        d += e;
        e += f;
        f += g;
        g += h;
        h += i;
        i += j;
        j += a;
    }
    return p + q + r + s + t + u + v + w + real((a ^ b) + (c ^ d) + (e ^ f) + (g ^ h) + (i ^ j));
}

// Frames that keep every preserved register, thrown through, not caught in.
STXLIB_TEST_NOINLINE double crowded(const int depth, const Thrower thrower) {
    long long a = depth + zero;
    const long long b = a * 3, c = b ^ 5, d = c + a, e = d * 7, g = e - b, h = g ^ c, i = h + 9, j = i * 3, k = j - 1;
    const double p = real(a) * 0.5, q = real(b) * 0.25, r = real(c) * 1.5, s = real(d) * 0.125;
    const double t = real(e) * 2.0, u = real(g) * 0.75, v = real(h) * 3.0, w = real(i) * 0.5;
    if (depth == 0) {
        thrower();
    } else {
        a += static_cast<long long>(crowded(depth - 1, thrower));
    }
    deep(1, throw_nothing);
    return p + q * r + s * t + u * v + w + real((a ^ b) + (c ^ d) + (e ^ g) + (h ^ i) + (j ^ k));
}
STXLIB_TEST_NOINLINE int through_crowded() {
    long long total = 0;
    for (int depth = 0; depth < 6; ++depth) {
        long long a = depth + zero, b = a * 5;
        const long long c = b ^ 9, d = c + 3, e = d * 3;
        const double p = real(a) * 0.5, q = real(b) * 1.5, r = real(c) * 2.0;
        try {
            static_cast<void>(crowded(depth, depth % 2 != 0 ? throw_int : throw_both));
        } catch (const int value) {
            a += value;
        } catch (const Base& base) {
            b += base.code;
        }
        total = total * 3 + a + b * 2 + (c ^ d) + e + static_cast<long long>(p + q * r);
    }
    return static_cast<int>(total % 1000003);
}

// Calls whose arguments go on the stack: on x86-64 Linux they are pushed for
// the one call, and the handler or cleanup it lands in expects them gone.
STXLIB_TEST_NOINLINE long long many(const Thrower thrower, const int a, const int b, const int c, const int d, const int e,
                                    const int f, const int g, const int h, const int i, const int j, const int k,
                                    const int l, const int m) {
    deep(1, thrower);
    return a + b + c + d + e + f + g + h + i + j + k + l + m;
}
STXLIB_TEST_NOINLINE long long stack_arguments(const Thrower thrower, const int from) {
    long long kept[4] = {from, from + 1, from + 2, from + 3};
    const Guard outer(1);
    long long total = 0;
    try {
        const Guard inner(2);
        total += many(thrower, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13);
        total += many(thrower, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 0);
    } catch (const int value) {
        total += value;
    }
    deep(1, throw_nothing);
    return total * 1000 + kept[0] * kept[1] + kept[2] * kept[3];
}
STXLIB_TEST_NOINLINE long long through_arguments() {
    long long total = stack_arguments(throw_nothing, 2) + stack_arguments(throw_int, 3);
    try {
        total += stack_arguments(throw_both, 4);
    } catch (const Base& base) {
        total += base.code;
    }
    return total;
}

// --- cleanups --------------------------------------------------------------------------

STXLIB_TEST_NOINLINE int nested(const int throws) {
    const Guard outer(1);
    try {
        const Guard second(2);
        try {
            const Guard third(3);
            if (throws > 0) throw 5;
        } catch (const int value) {
            const Guard fourth(4);
            try {
                const Guard fifth(5);
                throw Base(value);
            } catch (const Base& base) {
                if (throws > 1) throw;
                return base.code;
            }
        }
    } catch (const Base& base) {
        return 100 + base.code;
    }
    return 0;
}

struct ThrowsInside {
    ThrowsInside() = default;
    ThrowsInside(const ThrowsInside&) = delete;
    ThrowsInside& operator=(const ThrowsInside&) = delete;
    ~ThrowsInside() {
        try {
            throw 6;
        } catch (const int value) {
            guards = guards * 10 + value;
        }
    }
};
STXLIB_TEST_NOINLINE int during_cleanup() {
    try {
        const ThrowsInside inside;
        const Guard first(1);
        throw 'x';
    } catch (const char letter) {
        return letter;
    }
}

struct MayThrow {
    explicit MayThrow(const int value) {
        if (value > 0) throw value;
    }
    MayThrow(const MayThrow&) = delete;
    MayThrow& operator=(const MayThrow&) = delete;
    ~MayThrow() { guards = guards * 10 + 9; }
};
struct Holder {
    Guard first{1};
    MayThrow second;
    Guard third{3};
    explicit Holder(const int value) : second(value) {}
};
STXLIB_TEST_NOINLINE int constructing() {
    try {
        const Holder holder(8);
        return 0;
    } catch (const int value) {
        return value;
    }
}

STXLIB_TEST_NOINLINE int loops() {
    int sum = 0;
    for (int index = 0; index < 1000; ++index) {
        const Guard guard(0);
        try {
            if (index % 3 == 0) throw index;
            if (index % 3 == 1) throw Base(index);
            if (index > 990) break;
            continue;
        } catch (const int value) {
            sum += value;
            if (value % 2 != 0) continue;
        } catch (const Base& base) {
            sum -= base.code;
        }
        sum += 1;
    }
    return sum;
}

// --- lifetimes and counts -----------------------------------------------------------------

STXLIB_TEST_NOINLINE int by_value() {
    const int copied_before = copied;
    const int gone_before = gone;
    int code = 0;
    try {
        throw Base(21);
    } catch (Base base) {
        base.code += 1;
        code = base.code;
    }
    return code * 100 + (copied - copied_before) * 10 + (gone - gone_before);
}

struct CountUncaught {
    int* to;
    explicit CountUncaught(int* const target) : to(target) {}
    CountUncaught(const CountUncaught&) = delete;
    CountUncaught& operator=(const CountUncaught&) = delete;
    ~CountUncaught() { *to = std::uncaught_exceptions(); }
};
STXLIB_TEST_NOINLINE int uncaught_counts() {
    int inside = 0;
    int handler = 0;
    try {
        const CountUncaught count(&inside);
        throw 1;
    } catch (const int) {
        handler = std::uncaught_exceptions();
    }
    return inside * 10 + handler;
}

STXLIB_TEST_NOINLINE std::exception_ptr captured_from(const int depth, const Thrower thrower) {
    std::exception_ptr result;
    try {
        deep(depth, thrower);
    } catch (...) {
        result = std::current_exception();
    }
    return result;
}

STXLIB_TEST_NOINLINE void captured() {
    const int made_before = made;
    const int copied_before = copied;
    const int gone_before = gone;
    std::exception_ptr kept = captured_from(5, throw_both);
    int seen = 0;
    const void* first = nullptr;
    bool one = true;
    for (int round = 0; round < 3; ++round) {
        try {
            std::rethrow_exception(kept);
        } catch (const Base& base) {
            seen += base.code + base.kind();
            if (first == nullptr) first = &base;
            one = one && first == &base;
        }
    }
    try {
        try {
            std::rethrow_exception(kept);
        } catch (const Base&) {
            std::rethrow_exception(kept);
        }
    } catch (const Base& base) {
        seen += base.code;
        one = one && first == &base;
    }
    const int gone_while_kept = gone - gone_before;
    kept = nullptr;
    line("captured", seen, one, made - made_before, copied - copied_before, gone_while_kept, gone - gone_before);
}

// A pointer is caught by reference, once in each of two throws of one object.
STXLIB_TEST_NOINLINE int captured_pointer() {
    const std::exception_ptr kept = captured_from(0, throw_text);
    int seen = 0;
    try {
        try {
            std::rethrow_exception(kept);
        } catch (const char* const& text) {
            seen += text[0];
            std::rethrow_exception(kept);
        }
    } catch (const char* const& text) {
        seen += text[1];
    }
    return seen;
}

// --- a bare throw ---------------------------------------------------------------------------

STXLIB_TEST_NOINLINE int rethrown(const int times) {
    int sum = 0;
    try {
        try {
            throw Base(3);
        } catch (Base& base) {
            base.code += 10;
            ++sum;
            throw;
        }
    } catch (const Base& base) {
        sum += base.code;
    }
    for (int index = 0; index < times; ++index) {
        try {
            try {
                throw index;
            } catch (const int) {
                throw;
            }
        } catch (const int value) {
            sum += value;
        }
    }
    return sum;
}

// Called from a handler, asks what it is handling, and leaves it as it was.
STXLIB_TEST_NOINLINE int classify() {
    try {
        throw;
    } catch (const int value) {
        return 1000 + value;
    } catch (const Base& base) {
        return 2000 + base.code;
    } catch (...) {
        return 3000;
    }
}
STXLIB_TEST_NOINLINE int classified(const Thrower thrower) {
    try {
        deep(1, thrower);
    } catch (...) {
        const int first = classify();
        int inner = 0;
        try {
            throw 7;
        } catch (...) {
            inner = classify();
        }
        const int second = classify();
        return first == second ? first * 10000 + inner : -1;
    }
    return 0;
}

// The bare throw leaves the called function and the handler.
STXLIB_TEST_NOINLINE int passed_on(const bool another_first) {
    int sum = 0;
    try {
        try {
            throw 5;
        } catch (...) {
            if (another_first) {
                try {
                    throw 6;
                } catch (const int value) {
                    sum += value;
                }
            }
            deep(2, throw_current);
        }
    } catch (const int value) {
        sum += value + std::uncaught_exceptions() * 100;
    }
    return sum;
}

// --- frames --------------------------------------------------------------------------------------

STXLIB_TEST_NOINLINE int big_frame(const int from) {
    // Signed whatever the target's plain char is: room[200] holds a negative value.
    volatile signed char room[3000];
    for (int index = 0; index < 3000; index += 100) room[index] = static_cast<signed char>(from + index);
    try {
        deep(2, throw_int);
    } catch (const int value) {
        return value + room[200];
    }
    return 0;
}
STXLIB_TEST_NOINLINE int variable_frame(const int bytes) {
    volatile char* const room = static_cast<volatile char*>(__builtin_alloca(static_cast<std::size_t>(bytes)));
    room[bytes - 1] = 3;
    try {
        const Guard guard(7);
        deep(2, throw_int);
    } catch (const int value) {
        return value + room[bytes - 1];
    }
    return 0;
}

// The C++ library's own frames and types.
STXLIB_TEST_NOINLINE int library_at(std::vector<int>& numbers, const std::size_t index) {
    try {
        return numbers.at(index);
    } catch (const std::exception& error) {
        return dynamic_cast<const std::out_of_range*>(&error) != nullptr ? 1 : 0;
    }
}
STXLIB_TEST_NOINLINE int library_made() {
    try {
        std::rethrow_exception(std::make_exception_ptr(std::runtime_error("ab")));
    } catch (const std::exception& error) {
        return static_cast<int>(std::strlen(error.what()));
    }
}
STXLIB_TEST_NOINLINE int library_nested() {
    try {
        try {
            throw 3;
        } catch (...) {
            std::throw_with_nested(std::logic_error("outer"));
        }
    } catch (const std::logic_error& error) {
        try {
            std::rethrow_if_nested(error);
        } catch (const int value) {
            return value;
        }
    }
    return 0;
}

// --- frames that are not ours ------------------------------------------------------------------------

Thrower foreign_thrower = nullptr;

#if defined(_WIN32)
BOOL CALLBACK called_back(PINIT_ONCE, PVOID, PVOID*) {
    foreign_thrower();
    return TRUE;
}
STXLIB_TEST_NOINLINE void through_foreign_frames(const Thrower thrower) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    foreign_thrower = thrower;
    InitOnceExecuteOnce(&once, called_back, nullptr, nullptr);
}
#else
extern "C" int stxlib_test_called_back(const void* const first, const void* const second) {
    static_cast<void>(first);
    static_cast<void>(second);
    foreign_thrower();
    return 0;
}
STXLIB_TEST_NOINLINE void through_foreign_frames(const Thrower thrower) {
    int numbers[2] = {2, 1};
    foreign_thrower = thrower;
    std::qsort(numbers, 2, sizeof(int), stxlib_test_called_back);
}
#endif

int caught_inside = 0;
void throw_and_catch() {
    try {
        deep(2, throw_int);
    } catch (const int value) {
        caught_inside = value;
    }
}

// --- threads ----------------------------------------------------------------------------------------------

constexpr int thread_count = 4;

// Every thread throws one object, twice at once.
void rethrow_shared(const std::exception_ptr& kept, int& sum) {
    for (int round = 0; round < 2000; ++round) {
        try {
            try {
                std::rethrow_exception(kept);
            } catch (const Base& base) {
                sum += base.code;
                std::rethrow_exception(kept);
            }
        } catch (const Base& base) {
            sum += base.kind();
        }
    }
}
void threads() {
    const std::exception_ptr kept = captured_from(3, throw_both);
    int sums[thread_count]{};
    std::thread running[thread_count];
    for (int index = 0; index < thread_count; ++index) {
        running[index] = std::thread(rethrow_shared, std::cref(kept), std::ref(sums[index]));
    }
    for (std::thread& thread : running) thread.join();
    line("threads", sums[0], sums[1], sums[2], sums[3]);
}

int run_all(const bool stock) {
    line("which", which(throw_nothing), which(throw_both), which(throw_int), which(throw_diamond), which(throw_pointer),
         which(throw_null));
    line("which2", which(throw_text), which(throw_enum), which(throw_ambiguous), which(throw_hidden), which(throw_big));
    line("registers", keep_registers(7), keep_registers(12));
    const int none = nested(0);
    const int once = nested(1);
    const int twice = nested(2);
    line("nested", none, once, twice, guards);
    guards = 0;
    const int cleanup = during_cleanup();
    line("during-cleanup", cleanup, guards);
    line("by-value", by_value());
    guards = 0;
    line("loops", loops());
    guards = 0;
    const int constructed = constructing();
    line("constructing", constructed, guards);
    line("uncaught", uncaught_counts(), std::uncaught_exceptions());
    captured();
    if (!stock) line("captured-pointer", captured_pointer());
    line("rethrown", rethrown(50));
    line("classified", classified(throw_int), classified(throw_both), classified(throw_enum));
    line("passed-on", passed_on(false), passed_on(true));
    line("crowded", through_crowded());
    guards = 0;
    const long long arguments = through_arguments();
    line("arguments", arguments, guards);
    guards = 0;
    line("frames", big_frame(5), variable_frame(500));
    std::vector<int> numbers(3, 9);
    line("library", library_at(numbers, 3), library_made(), library_nested());
    through_foreign_frames(throw_and_catch);
    line("inside-foreign", caught_inside);
    threads();
    return 0;
}

// --- modes that end the process ------------------------------------------------------------------------------

struct MustNotRun {
    MustNotRun() = default;
    MustNotRun(const MustNotRun&) = delete;
    MustNotRun& operator=(const MustNotRun&) = delete;
    ~MustNotRun() { line("unwound before the report"); }
};
struct ThrowsOut {
    ThrowsOut() = default;
    ThrowsOut(const ThrowsOut&) = delete;
    ThrowsOut& operator=(const ThrowsOut&) = delete;
    ~ThrowsOut() noexcept(false) { deep(1, throw_both); }
};
struct ThrowsOutOfNoexcept {
    ThrowsOutOfNoexcept() = default;
    ThrowsOutOfNoexcept(const ThrowsOutOfNoexcept&) = delete;
    ThrowsOutOfNoexcept& operator=(const ThrowsOutOfNoexcept&) = delete;
    ~ThrowsOutOfNoexcept() { deep(1, throw_both); }
};

STXLIB_TEST_NOINLINE void leaves_noexcept() noexcept { deep(2, throw_both); }

[[noreturn]] void look_and_exit() {
    try {
        std::rethrow_exception(std::current_exception());
    } catch (const int value) {
        line("terminate handler sees", value);
    }
    std::_Exit(3);
}

void stopping(const char* const mode) {
    if (std::strcmp(mode, "uncaught") == 0) {
        const MustNotRun guard;
        deep(2, throw_both);
    } else if (std::strcmp(mode, "foreign") == 0) {
        try {
            const MustNotRun guard;
            through_foreign_frames(throw_int);
        } catch (...) {
            line("caught across a frame that is not ours");
        }
    } else if (std::strcmp(mode, "noexcept") == 0) {
        leaves_noexcept();
    } else if (std::strcmp(mode, "destructor") == 0) {
        const ThrowsOutOfNoexcept inside;
    } else if (std::strcmp(mode, "cleanup_throw") == 0) {
        try {
            const ThrowsOut inside;
            throw 1;
        } catch (const int) {
            line("the first exception was caught");
        }
    } else if (std::strcmp(mode, "rethrow_nothing") == 0) {
        throw_current();
    } else if (std::strcmp(mode, "rethrow_empty") == 0) {
        std::rethrow_exception(std::exception_ptr());
    } else if (std::strcmp(mode, "terminate_handler") == 0) {
        std::set_terminate(look_and_exit);
        const MustNotRun guard;
        deep(2, throw_int);
    }
}

} // namespace

int main(const int count, char** const arguments) {
    const char* const mode = count > 1 ? arguments[1] : "all";
    if (std::strcmp(mode, "all") == 0) return run_all(false);
    // libc++abi and libstdc++ crash when a thrown pointer is kept, thrown again
    // and caught by reference, so their run leaves that case out.
    if (std::strcmp(mode, "stock") == 0) return run_all(true);
    line("before the throw");
    try {
        // A handler for what no mode throws: ours, passed over by the search.
        stopping(mode);
    } catch (const Colour) {
        line("the wrong handler");
    }
    line("came back");
    return 0;
}
