// Where stx_minmallocpp's time per call goes, layer by layer. Not a test:
// it checks nothing and is not registered with ctest. The allocator's
// sources are linked directly (no stxlib_state, no stxlib::memory), built
// as stxlib_state builds them and without the entry and exit checks.
//
// One workload, an allocate and release pair of one size, timed through
// each layer of the fast path, so the difference between two rows is the
// cost of what the lower row leaves out:
//
//   public        allocate(size, alignment) and release(address): what
//                 stxlib_state calls. Reads the thread's heap pointer in
//                 each call.
//   heap passed   allocate_with and release_with: the caller already has
//                 its heap. Public minus this is the thread-local read.
//   class passed  allocate_class_with and release_with: the caller also
//                 knows the size class (a size fixed at compile time).
//                 Heap passed minus this is the argument checks and the
//                 class arithmetic.
//   take only     take_block on the class entry, and release_with: no
//                 call into the slow path's wrapper at all.
//   pointer read  reading the thread's heap pointer and nothing else, in a
//                 function of its own (so it includes one call and return).
//   host malloc   the host's malloc and free, for scale.
//
// Nanoseconds per call (an allocate or a release), best of `repeats`.
//
// With --growth it measures capacity out and growth in place instead
// (allocate_at_least, resize_in_place): vectors pushed one element at a
// time to 64 MiB in all, their capacity doubled on each growth from 4
// elements (as stxlib's grown_capacity does), with 8-byte elements, 24-byte
// elements, and 1-byte text with a terminating zero (as Utf8String
// allocates); alone, with a busy neighbour (blocks of 1 KiB to 1 MiB
// allocated between growths, the last 32 kept live), and as four vectors
// grown in turn. Each in five ways:
//   copy          allocate the doubled size, copy, release (what every
//                 caller does today);
//   capacity out  the same with allocate_at_least, every byte it reports
//                 used as capacity;
//   in place      resize_in_place to the doubled size first; allocate and
//                 copy only when it gives 0;
//   both          in place, and capacity out on the moves;
//   host realloc  the host's realloc, for scale.
// Columns: ns per push, MiB copied, moves (growths that allocated a new
// block), page faults (getrusage's minor faults), best of `growth_repeats`
// by time. Then the fast path's price: allocate against allocate_at_least
// pairs.

#include "state/stx_minmallocpp/heap.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/resource.h>

namespace {

using stxlib::usize;
using namespace stxlib::stx_minmallocpp;

constexpr int repeats = 9;
constexpr usize rounds = 4000000;

[[nodiscard]] double seconds_now() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const double result = std::chrono::duration<double>(now.time_since_epoch()).count();
    return result;
}

void touch(void* const block) {
    volatile unsigned char* const bytes = static_cast<volatile unsigned char*>(block);
    bytes[0] = 1;
}

[[nodiscard]] double per_call(const double best_seconds) {
    const double result = best_seconds * 1e9 / static_cast<double>(rounds * 2);
    return result;
}

[[nodiscard]] double time_public(const usize size) {
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            void* const block = allocate(size, 16);
            touch(block);
            static_cast<void>(release(block));
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

[[nodiscard]] double time_heap_passed(const usize size) {
    Heap& heap = *current_heap;
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            void* const block = allocate_with(heap, size, 16);
            touch(block);
            static_cast<void>(release_with(heap, block));
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

[[nodiscard]] double time_class_passed(const usize size) {
    Heap& heap = *current_heap;
    const usize class_index = class_of(size);
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            void* const block = allocate_class_with(heap, class_index);
            touch(block);
            static_cast<void>(release_with(heap, block));
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

[[nodiscard]] double time_take_only(const usize size) {
    Heap& heap = *current_heap;
    ClassEntry& entry = heap.entries[class_of(size)];
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            // The pair releases what it took, so the current word is never empty.
            void* const block = take_block(entry);
            touch(block);
            static_cast<void>(release_with(heap, block));
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

// In a function of its own, as each public call reads it: the compiler
// would otherwise read it once for the whole loop.
[[gnu::noinline]] Heap* read_pointer() {
    Heap* const heap = current_heap;
    return heap;
}

[[nodiscard]] double time_pointer_read() {
    double best = 1e30;
    volatile stxlib::uptr sink = 0;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds * 2; ++round) {
            sink = reinterpret_cast<stxlib::uptr>(read_pointer());
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    static_cast<void>(sink);
    return per_call(best);
}

[[nodiscard]] double time_host(const usize size) {
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            void* const block = std::malloc(size);
            touch(block);
            std::free(block);
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

// ---- growth ------------------------------------------------------------------------

constexpr int growth_repeats = 5;
constexpr usize growth_limit = static_cast<usize>(64) * 1024 * 1024;

enum class Way : int { copy, capacity_out, in_place, both, host_realloc };

[[nodiscard]] long minor_faults() {
    rusage usage{};
    static_cast<void>(::getrusage(RUSAGE_SELF, &usage));
    return usage.ru_minflt;
}

struct Grower final {
    unsigned char* data{nullptr};
    usize count{0};    // elements
    usize capacity{0}; // elements
    usize copied{0};   // bytes
    usize moves{0};
};

// An element's bytes, and the bytes a block holds beyond its elements (a
// text's terminating zero, as stxlib's Utf8String allocates).
struct Shape final {
    usize element{8};
    usize extra{0};
};

// Room for one more element: twice the capacity (at least 4), as
// grown_capacity gives.
void grow(Grower& vector, const Way way, const Shape shape) {
    const usize elements = vector.capacity < 4 ? 4 : vector.capacity * 2;
    const usize wanted = elements * shape.element + shape.extra;
    if (way == Way::host_realloc) {
        vector.data = static_cast<unsigned char*>(std::realloc(vector.data, wanted));
        vector.capacity = elements;
        return;
    }
    if (vector.data != nullptr && (way == Way::in_place || way == Way::both)) {
        const usize grown = resize_in_place(vector.data, wanted);
        if (grown != 0) {
            vector.capacity = (grown - shape.extra) / shape.element;
            return;
        }
    }
    unsigned char* fresh = nullptr;
    usize bytes = wanted;
    if (way == Way::capacity_out || way == Way::both) {
        const SizedBlock made = allocate_at_least(wanted, 16);
        fresh = static_cast<unsigned char*>(made.address);
        bytes = made.bytes;
    } else {
        fresh = static_cast<unsigned char*>(allocate(wanted, 16));
    }
    if (vector.data != nullptr) {
        std::memcpy(fresh, vector.data, vector.count * shape.element);
        vector.copied = vector.copied + vector.count * shape.element;
        vector.moves = vector.moves + 1;
        static_cast<void>(release(vector.data));
    }
    vector.data = fresh;
    vector.capacity = (bytes - shape.extra) / shape.element;
}

void push(Grower& vector, const Way way, const Shape shape, const stxlib::u64 value) {
    if (vector.count == vector.capacity) grow(vector, way, shape);
    std::memcpy(vector.data + vector.count * shape.element, &value, shape.element < 8 ? shape.element : 8);
    vector.count = vector.count + 1;
}

void drop(Grower& vector, const Way way) {
    if (way == Way::host_realloc) {
        std::free(vector.data);
    } else if (vector.data != nullptr) {
        static_cast<void>(release(vector.data));
    }
    vector = Grower{};
}

struct GrowthResult final {
    double ns_per_push{1e30};
    double mib_copied{0};
    usize moves{0};
    long faults{0};
};

// `vectors` vectors pushed in turn to growth_limit / vectors bytes each;
// with `busy`, a neighbour allocates between growths.
[[nodiscard]] GrowthResult time_growth(const Way way, const Shape shape, const usize vectors, const bool busy) {
    GrowthResult best{};
    for (int repeat = 0; repeat < growth_repeats; ++repeat) {
        Grower growers[4]{};
        void* neighbours[32]{};
        usize next_neighbour = 0;
        stxlib::u64 draw = 0x9E3779B97F4A7C15ULL;
        const usize each = growth_limit / vectors;
        const usize pushes = each / shape.element;
        const long faults_before = minor_faults();
        const double start = seconds_now();
        for (usize index = 0; index < pushes; ++index) {
            for (usize which = 0; which < vectors; ++which) {
                Grower& vector = growers[which];
                const bool growing = vector.count == vector.capacity;
                push(vector, way, shape, index);
                if (busy && growing) {
                    // A neighbour's block, between growths: 1 KiB to 1 MiB.
                    draw = draw * 6364136223846793005ULL + 1442695040888963407ULL;
                    const usize size = static_cast<usize>(1024) << ((draw >> 33) % 11);
                    if (neighbours[next_neighbour] != nullptr) static_cast<void>(release(neighbours[next_neighbour]));
                    neighbours[next_neighbour] = allocate(size, 16);
                    touch(neighbours[next_neighbour]);
                    next_neighbour = (next_neighbour + 1) % 32;
                }
            }
        }
        const double elapsed = seconds_now() - start;
        const long faults = minor_faults() - faults_before;
        usize copied = 0;
        usize moves = 0;
        for (usize which = 0; which < vectors; ++which) {
            copied = copied + growers[which].copied;
            moves = moves + growers[which].moves;
            drop(growers[which], way);
        }
        for (void* const block : neighbours) {
            if (block != nullptr) static_cast<void>(release(block));
        }
        trim();
        const double per_push = elapsed * 1e9 / static_cast<double>(pushes * vectors);
        if (per_push < best.ns_per_push) {
            best = GrowthResult{.ns_per_push = per_push,
                                .mib_copied = static_cast<double>(copied) / (1024.0 * 1024.0),
                                .moves = moves,
                                .faults = faults};
        }
    }
    return best;
}

// One loop per call, so neither loop carries a test of which.
template <bool sized>
[[nodiscard]] double time_pairs(const usize size) {
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        for (usize round = 0; round < rounds; ++round) {
            void* block = nullptr;
            if constexpr (sized) {
                block = allocate_at_least(size, 16).address;
            } else {
                block = allocate(size, 16);
            }
            touch(block);
            static_cast<void>(release(block));
        }
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    return per_call(best);
}

int growth_main() {
    const char* const ways[] = {"copy", "capacity out", "in place", "both", "host realloc"};
    struct Setting final {
        const char* name;
        Shape shape;
        usize vectors;
        bool busy;
    };
    const Setting settings[] = {
        {"8 B alone", {8, 0}, 1, false},      {"24 B alone", {24, 0}, 1, false},
        {"text alone", {1, 1}, 1, false},     {"8 B busy", {8, 0}, 1, true},
        {"8 B four", {8, 0}, 4, false},
    };
    std::printf("vectors grown to 64 MiB in all, best of %d\n", growth_repeats);
    std::printf("%-15s %-13s %10s %11s %6s %8s\n", "setting", "way", "ns/push", "MiB copied", "moves", "faults");
    for (const Setting& setting : settings) {
        for (int way = 0; way <= static_cast<int>(Way::host_realloc); ++way) {
            const GrowthResult result = time_growth(static_cast<Way>(way), setting.shape, setting.vectors, setting.busy);
            std::printf("%-15s %-13s %10.3f %11.1f %6zu %8ld\n", setting.name, ways[way], result.ns_per_push,
                        result.mib_copied, result.moves, result.faults);
        }
    }
    std::printf("\nallocate and release pairs, ns per call, best of %d\n", repeats);
    std::printf("%-8s %10s %18s\n", "size", "allocate", "allocate_at_least");
    const usize sizes[] = {16, 64, 1024};
    for (const usize size : sizes) std::printf("%-8zu %10.2f %18.2f\n", size, time_pairs<false>(size), time_pairs<true>(size));
    return 0;
}

} // namespace

int main(const int argc, char** const argv) {
    if (argc > 1 && std::strcmp(argv[1], "--growth") == 0) return growth_main();
    // Give this thread its heap and a current page of each size used.
    const usize sizes[] = {16, 64, 1024};
    for (const usize size : sizes) {
        void* const first = allocate(size, 16);
        static_cast<void>(release(first));
    }
    std::printf("%-8s %8s %12s %13s %10s %13s %12s   (ns per call, best of %d)\n", "size", "public", "heap passed",
                "class passed", "take only", "pointer read", "host malloc", repeats);
    for (const usize size : sizes) {
        std::printf("%-8zu %8.2f %12.2f %13.2f %10.2f %13.2f %12.2f\n", size, time_public(size), time_heap_passed(size),
                    time_class_passed(size), time_take_only(size), time_pointer_read(), time_host(size));
    }
    return 0;
}
