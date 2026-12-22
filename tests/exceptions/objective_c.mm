// Objective-C++ on STXlib's own exception runtime (src/hosted/exceptions).
// objective_c.expected is what the same program prints on the system's
// runtime (the Command Line Tools' clang++, no other library). An NSException is thrown by the system's runtime and
// carried by its unwinder through our C++ frames; a C++ exception is ours and
// meets the clauses of Objective-C++ frames, whose types are not C++'s.
// Shown, for each: cleanups run exactly once, a clause takes what it names
// and nothing else, a rethrow goes on as the same exception, and nothing is
// left in flight.
//
// The modes, each of which stops on STXlib's runtime with a report:
//   system    a C++ exception out of a block Foundation calls
//   noexcept  an NSException out of a noexcept function

#import <Foundation/Foundation.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>

namespace {

int live = 0;
int destroyed = 0;

struct Counted final {
    Counted() { live = live + 1; }
    ~Counted() {
        live = live - 1;
        destroyed = destroyed + 1;
    }
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
};

struct Failure final {
    explicit Failure(const int given) : value(given) { live = live + 1; }
    Failure(const Failure& other) : value(other.value) { live = live + 1; }
    ~Failure() { live = live - 1; }
    Failure& operator=(const Failure&) = delete;
    int value;
};

__attribute__((noinline)) void throw_objective_c() {
    @throw [NSException exceptionWithName:@"Probe" reason:@"asked for" userInfo:nil];
}

__attribute__((noinline)) void throw_from_foundation() {
    NSArray* const empty = [NSArray array];
    static_cast<void>([empty objectAtIndex:3]);
}

__attribute__((noinline)) void throw_cpp() {
    throw Failure(7);
}

template <void (*Thrower)()>
__attribute__((noinline)) void through_frame() {
    const Counted first;
    Thrower();
    std::puts("returned");
}

// Its catch names a C++ type, which no NSException is.
template <void (*Thrower)()>
__attribute__((noinline)) void past_cpp_clause() {
    const Counted first;
    try {
        through_frame<Thrower>();
    } catch (const std::exception&) {
        std::puts("  wrong: std::exception took it");
    }
}

// Its @catch names an Objective-C class, which no C++ exception is.
__attribute__((noinline)) void past_objective_c_clause() {
    @try {
        through_frame<&throw_cpp>();
    } @catch (NSException* exception) {
        std::printf("  wrong: NSException took it, %s\n", [[exception name] UTF8String]);
    }
}

void done(const char* const name) {
    std::printf("%s: live %d destroyed %d in flight %d\n", name, live, destroyed, std::uncaught_exceptions());
    destroyed = 0;
}

void objective_c_through_cpp() {
    @try {
        past_cpp_clause<&throw_objective_c>();
    } @catch (NSException* exception) {
        std::printf("  caught %s\n", [[exception name] UTF8String]);
    }
    done("NSException through C++ frames");

    @try {
        past_cpp_clause<&throw_from_foundation>();
    } @catch (NSException* exception) {
        std::printf("  caught %s\n", [[exception name] UTF8String]);
    }
    done("Foundation's own");
}

void objective_c_in_cpp_handler() {
    try {
        past_cpp_clause<&throw_objective_c>();
    } catch (...) {
        std::puts("  caught by catch (...)");
    }
    done("NSException in catch (...)");

    @try {
        try {
            past_cpp_clause<&throw_objective_c>();
        } catch (...) {
            const Counted held;
            throw;
        }
    } @catch (NSException* exception) {
        std::printf("  rethrown %s\n", [[exception name] UTF8String]);
    }
    done("NSException rethrown by C++");

    try {
        past_cpp_clause<&throw_objective_c>();
    } catch (...) {
        try {
            through_frame<&throw_cpp>();
        } catch (const Failure& failure) {
            std::printf("  inside it %d\n", failure.value);
        }
    }
    done("a C++ exception inside its handler");
}

void cpp_through_objective_c() {
    try {
        past_objective_c_clause();
    } catch (const Failure& failure) {
        std::printf("  caught %d\n", failure.value);
    }
    done("C++ past @catch (NSException*)");

    try {
        @try {
            through_frame<&throw_cpp>();
        } @finally {
            std::puts("  @finally");
        }
    } catch (const Failure& failure) {
        std::printf("  caught %d\n", failure.value);
    }
    done("C++ through @finally");

    try {
        @autoreleasepool {
            through_frame<&throw_cpp>();
        }
    } catch (const Failure& failure) {
        std::printf("  caught %d\n", failure.value);
    }
    done("C++ through @autoreleasepool");

    @try {
        through_frame<&throw_cpp>();
    } @catch (...) {
        std::puts("  caught by @catch (...)");
    }
    done("C++ in @catch (...)");

    try {
        @try {
            through_frame<&throw_cpp>();
        } @catch (...) {
            const Counted held;
            @throw;
        }
    } catch (const Failure& failure) {
        std::printf("  rethrown %d\n", failure.value);
    }
    done("C++ rethrown by @throw");
}

void out_of_a_system_frame() {
    try {
        [@[ @1 ] enumerateObjectsUsingBlock:^(id, NSUInteger, BOOL*) {
          throw_cpp();
        }];
    } catch (const Failure& failure) {
        std::printf("caught %d\n", failure.value);
    }
}

__attribute__((noinline)) void promises() noexcept {
    throw_objective_c();
}

} // namespace

int main(const int argc, char** const argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    @autoreleasepool {
        if (argc >= 2 && std::strcmp(argv[1], "system") == 0) {
            std::puts("before the throw");
            out_of_a_system_frame();
            return 0;
        }
        if (argc >= 2 && std::strcmp(argv[1], "noexcept") == 0) {
            std::puts("before the throw");
            promises();
            return 0;
        }
        for (int round = 0; round < 2; ++round) {
            objective_c_through_cpp();
            objective_c_in_cpp_handler();
            cpp_through_objective_c();
        }
    }
    return 0;
}
