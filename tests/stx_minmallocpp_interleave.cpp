// The interleaving checker for stx_minmallocpp's ownership protocol.
//
// The allocator's own code is the model (the owner, 2026-11-15). Its
// sources are compiled here with STXLIB_STX_MINMALLOCPP_INTERLEAVE, which
// turns each mark before an operation on shared memory (page.hpp,
// STX_MINMALLOCPP_STEP; the atomic steps of proofs/
// stx_minmallocpp_graph.md, section 5) into a call that parks the thread
// until this checker gives it the turn. Only one thread runs between two
// marks, so a run is one exact ordering of the steps, chosen by a schedule.
// The checker runs a scenario under every schedule with at most
// `preemptions` forced switches, each in a fresh child process (so each
// starts from an untouched allocator), and fails if any run:
//   - stops on one of the allocator's own checks (STX_MINMALLOCPP_CHECK,
//     the integrity stops; they are compiled in),
//   - refuses a release the scenario is entitled to make,
//   - deadlocks (every thread that is not finished waits for a lock),
//   - or leaves, after every block has been released and the main thread
//     has trimmed, a page that was not given back: a lost release.
//
// What a pass means: for these scenarios, with 2 controlled threads, every
// ordering of the steps with up to `preemptions` forced switches keeps the
// properties above. It is exhaustive within that bound, on the code as
// compiled, under a sequentially consistent memory model (one thread runs
// at a time; the allocator's cross-thread steps use sequentially consistent
// or acquire/release operations). It says nothing beyond the bound, the
// scenarios, or about weaker hardware orderings of the relaxed reads.
//
// A switch is forced when the checker gives the turn to another thread
// although the thread that ran last could go on. Switches when a thread
// finishes or waits for a lock are free.
//
// POSIX only (fork). Usage:
//   stxlib_stx_minmallocpp_interleave [preemptions] [--shard K/N]  (default 2)
//   stxlib_stx_minmallocpp_interleave <preemptions> <scenario> <rank>...
//   stxlib_stx_minmallocpp_interleave --check-shards
// The second form runs one schedule in this process, for a debugger: the
// ranks are the ones a failure printed.
//
// Sharding (`--shard K/N`, tests/shard.hpp; STXlib CI budget, owner: no test
// over a minute; the whole search took 94 s on stxlib#16's linux-glibc asan
// leg, 56 s plain on the M4, nearly all of it one fork per schedule). The
// search is depth first, and each run's trace gives the next schedule, so
// runs cannot be dealt out one by one. They are dealt out by subtree: every
// schedule other than the scenario's first (rank 0 at every decision) has a
// first decision p where it takes a rank r > 0, and the schedules with the
// same (p, r) are exactly the ones a depth-first search from the root
// "rank 0 at the decisions before p, then r" reaches when it changes only
// decisions after p (explore_from). The items, numbered across the
// scenarios in order, are each scenario's first schedule and then its
// (p, r) pairs within the budget, read from the first schedule's trace;
// shard K runs the items whose number is K modulo N. Every shard runs each
// scenario's first schedule, for its trace, and counts it only when it owns
// it. So the N shards together run every schedule of the whole search
// exactly once. One (p, r) subtree can hold much of a scenario (shard 3 of
// 7 took 70 s under TSan on stxlib#16, the others under 60), so the subtrees
// are dealt out a second level down the same way (dealing_depth,
// explore_dealt): each (p, r) subtree's first schedule is an item, and so
// is each subtree below it by a later decision (q, r'); every shard runs
// every (p, r) subtree's first schedule for its trace. `--check-shards` forks nothing: on made-up decision trees it
// compares the schedules the whole search runs with those the shards run
// for several shard counts and budgets, each schedule exactly once
// (stxlib_stx_minmallocpp_interleave_partition).

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/heap.hpp"

#include "shard.hpp"
#include "threads_available.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace {

using stxlib::uptr;
using stxlib::usize;
using namespace stxlib::stx_minmallocpp;

// ---- the turn ----------------------------------------------------------------------

constexpr int thread_limit = 2;
constexpr int nobody = -1;

enum class Status : int {
    not_started = 0,
    // At a mark, able to take its next step.
    parked = 1,
    running = 2,
    // At a mark, waiting for a lock another thread holds.
    blocked = 3,
    finished = 4,
};

std::mutex turn_mutex;
std::condition_variable turn_changed;
int turn = nobody;
Status status[thread_limit] = {Status::not_started, Status::not_started};
// The controlled thread's index; nobody for any other thread, whose marks
// do nothing.
thread_local int self = nobody;

// Parks the calling controlled thread as `as` and waits for the turn.
void hand_over(const Status as) {
    std::unique_lock<std::mutex> lock(turn_mutex);
    status[self] = as;
    turn = nobody;
    turn_changed.notify_all();
    while (turn != self) turn_changed.wait(lock);
    status[self] = Status::running;
}

void enter_control(const int index) {
    self = index;
    hand_over(Status::parked);
}

void leave_control() {
    const std::unique_lock<std::mutex> lock(turn_mutex);
    status[self] = Status::finished;
    turn = nobody;
    self = nobody;
    turn_changed.notify_all();
}

} // namespace

namespace stxlib::stx_minmallocpp {

void interleave_step() noexcept {
    if (self == nobody) return;
    hand_over(Status::parked);
}

void interleave_blocked() noexcept {
    if (self == nobody) {
        std::this_thread::yield();
        return;
    }
    hand_over(Status::blocked);
}

} // namespace stxlib::stx_minmallocpp

namespace {

// ---- scenarios ---------------------------------------------------------------------

// The largest class of medium pages: 8 blocks to a page, one bitmap word,
// so a page fills in eight allocations and each operation has few steps;
// and a heap may hold 8 pages of it, so a release into an abandoned page
// by a heap that is allocating the class claims the page. (It never does
// for the classes of large pages, where the current page is the heap's
// whole allowance: with one of those, as this file first had it, the
// claim was not exercised.)
constexpr usize block_bytes = 65536;
constexpr usize page_capacity = 8;
constexpr usize block_limit = 12;

static_assert(class_table.shapes[class_of(block_bytes)].capacity == page_capacity &&
                  class_table.shapes[class_of(block_bytes)].page_slices * 2 <= keep_slices,
              "the scenarios' class: 8 blocks to a page, and a heap may hold more than one page of it");

// What a scenario's threads share. Each thread's `before` runs on that
// thread before it is controlled (its marks do nothing), so it may set up
// what the controlled part needs; `body` runs under the checker.
struct Shared final {
    void* blocks[block_limit]{};
    bool failed{false};
};

struct Scenario final {
    const char* name;
    void (*before[thread_limit])(Shared& shared);
    void (*body[thread_limit])(Shared& shared);
};

void nothing(Shared& shared) { static_cast<void>(shared); }

void release_one(Shared& shared, const usize index) {
    if (release(shared.blocks[index]) != Release::released) shared.failed = true;
    shared.blocks[index] = nullptr;
}

void allocate_into(Shared& shared, const usize first, const usize count) {
    for (usize index = first; index < first + count; ++index) {
        shared.blocks[index] = allocate(block_bytes, 16);
        if (shared.blocks[index] == nullptr) shared.failed = true;
    }
}

// 1. A release from another thread races the owner finding its page full
// and abandoning it.
void fill_page(Shared& shared) { allocate_into(shared, 0, page_capacity); }
void allocate_past_full(Shared& shared) {
    allocate_into(shared, 8, 1);
    release_one(shared, 8);
}
void release_first_two(Shared& shared) {
    release_one(shared, 0);
    release_one(shared, 1);
}

// 2. Two threads release the last blocks of an abandoned page: one whose
// heap keeps the page (it has a current page of the class, block 8's), one
// with no heap.
void fill_and_move_on(Shared& shared) { allocate_into(shared, 0, page_capacity + 1); }
void release_low_half(Shared& shared) {
    for (usize index = 0; index < 4; ++index) release_one(shared, index);
}
void release_high_half(Shared& shared) {
    for (usize index = 4; index < 8; ++index) release_one(shared, index);
}

// 3. The owner merges, frees the page and makes it again while another
// thread's release of the page's last block is between its bit and its
// announcement.
void allocate_two(Shared& shared) { allocate_into(shared, 0, 2); }
void release_trim_remake(Shared& shared) {
    release_one(shared, 0);
    trim();
    allocate_into(shared, 2, 1);
    release_one(shared, 2);
}
void release_second(Shared& shared) { release_one(shared, 1); }

// 4. A thread's exit abandons a part-used page while another thread
// releases its blocks.
void allocate_three(Shared& shared) { allocate_into(shared, 0, 3); }
void release_three(Shared& shared) {
    for (usize index = 0; index < 3; ++index) release_one(shared, index);
}

// 5. Two threads whose heaps both keep pages release into the same
// abandoned page.
void allocate_own_block(Shared& shared) { allocate_into(shared, 9, 1); }
void release_zero(Shared& shared) { release_one(shared, 0); }
void release_one_and_own(Shared& shared) {
    release_one(shared, 1);
    release_one(shared, 9);
}

// 6. A page of one block grows into the slices after it, and shrinks back,
// while another thread releases the page of one block that holds those
// slices (a release into a page it does not own, which frees it under the
// structure lock) and allocates a new one, which may take them first.
constexpr usize single_bytes = static_cast<usize>(1) << 20;
void allocate_two_singles(Shared& shared) {
    shared.blocks[10] = allocate(single_bytes, 16);
    shared.blocks[11] = allocate(single_bytes, 16);
    if (shared.blocks[10] == nullptr || shared.blocks[11] == nullptr) shared.failed = true;
}
void grow_and_shrink(Shared& shared) {
    const usize grown = resize_in_place(shared.blocks[10], 2 * single_bytes);
    if (grown != 0 && grown != 2 * single_bytes) shared.failed = true;
    if (resize_in_place(shared.blocks[10], single_bytes / 2) != single_bytes / 2) shared.failed = true;
}
void release_neighbour_and_allocate(Shared& shared) {
    release_one(shared, 11);
    shared.blocks[9] = allocate(single_bytes, 16);
    if (shared.blocks[9] == nullptr) shared.failed = true;
}

constexpr Scenario scenarios[] = {
    {"release races abandon", {fill_page, nothing}, {allocate_past_full, release_first_two}},
    {"two releasers finish a page", {fill_and_move_on, nothing}, {release_low_half, release_high_half}},
    {"owner frees and remakes under a release", {allocate_two, nothing}, {release_trim_remake, release_second}},
    {"thread exit races releases", {allocate_three, nothing}, {nothing, release_three}},
    {"two keepers claim one page", {fill_and_move_on, allocate_own_block}, {release_zero, release_one_and_own}},
    {"a page of one block resizes by its neighbour", {allocate_two_singles, nothing},
     {grow_and_shrink, release_neighbour_and_allocate}},
};

constexpr usize scenario_count = sizeof(scenarios) / sizeof(scenarios[0]);

// ---- one run ----------------------------------------------------------------------

// One decision of a run: which runnable thread was given the turn (its
// rank: 0 is "the one that ran last, else the lowest"), out of how many,
// and whether choosing another was a forced switch.
struct Decision final {
    int rank{0};
    int choices{0};
    bool forced{false};
};

void run_thread(const Scenario& scenario, const int index, Shared& shared) {
    scenario.before[index](shared);
    enter_control(index);
    scenario.body[index](shared);
    // The thread's exit, under the checker.
    end_thread();
    leave_control();
}

// The pages that hold the scenario's blocks, as (the region's book, head
// slice), read while the blocks are live.
struct PageSeen final {
    uptr book{0};
    usize head{0};
};

[[nodiscard]] PageSeen page_holding(const void* const block) {
    const uptr value = reinterpret_cast<uptr>(block);
    const uptr book = book_of_cell(directory_cell(static_cast<usize>(value >> region_shift)));
    const uptr base = region_base_of(value);
    const usize slice = static_cast<usize>(value - base) >> slice_shift;
    const stxlib::u32 code = slice_heads(book)[slice].load();
    const PageSeen seen{.book = book, .head = head_of_code(code)};
    return seen;
}

// Runs the scenario under `prefix` (ranks for the first decisions; rank 0
// after them), records every decision, and returns 0 when the run kept
// every property. Runs in a process of its own.
[[nodiscard]] int run_schedule(const Scenario& scenario, const std::vector<int>& prefix, std::vector<Decision>& trace) {
    Shared shared{};
    std::vector<std::thread> threads{};
    for (int index = 0; index < thread_limit; ++index) {
        threads.emplace_back(run_thread, std::cref(scenario), index, std::ref(shared));
        std::unique_lock<std::mutex> lock(turn_mutex);
        while (status[index] == Status::not_started) turn_changed.wait(lock);
    }
    // Every block exists now; note their pages before any is released.
    std::vector<PageSeen> pages{};
    for (usize index = 0; index < block_limit; ++index) {
        if (shared.blocks[index] != nullptr) pages.push_back(page_holding(shared.blocks[index]));
    }
    int last = nobody;
    for (;;) {
        std::unique_lock<std::mutex> lock(turn_mutex);
        while (turn != nobody) turn_changed.wait(lock);
        int order[thread_limit] = {nobody, nobody};
        int choices = 0;
        bool waiting = false;
        const bool last_can_go = last != nobody && status[last] == Status::parked;
        if (last_can_go) {
            order[choices] = last;
            choices = choices + 1;
        }
        for (int index = 0; index < thread_limit; ++index) {
            if (status[index] == Status::blocked) waiting = true;
            if (status[index] != Status::parked || index == last) continue;
            order[choices] = index;
            choices = choices + 1;
        }
        if (choices == 0) {
            // Every unfinished thread waits for a lock. The threads are still
            // parked, so the process ends here, without unwinding them.
            if (waiting) ::_exit(4);
            break;
        }
        const usize decision = trace.size();
        const int rank = decision < prefix.size() ? prefix[decision] : 0;
        if (rank >= choices) ::_exit(5); // the prefix does not fit this run
        trace.push_back(Decision{.rank = rank, .choices = choices, .forced = last_can_go});
        const int chosen = order[rank];
        // A thread that waited for a lock may try again once another has run.
        for (int index = 0; index < thread_limit; ++index) {
            if (index != chosen && status[index] == Status::blocked) status[index] = Status::parked;
        }
        last = chosen;
        status[chosen] = Status::running;
        turn = chosen;
        turn_changed.notify_all();
    }
    for (std::thread& thread : threads) thread.join();
    if (shared.failed) return 6;
    // The blocks left live do not overlap.
    for (usize first = 0; first < block_limit; ++first) {
        for (usize second = 0; second < block_limit; ++second) {
            const uptr low = reinterpret_cast<uptr>(shared.blocks[first]);
            const uptr high = reinterpret_cast<uptr>(shared.blocks[second]);
            if (first == second || low == 0 || high == 0 || low > high) continue;
            if (low + usable_size(shared.blocks[first]) > high) return 10;
        }
    }
    // The main thread releases what the scenario left and trims; then every
    // page the scenario used must have been given back.
    for (usize index = 0; index < block_limit; ++index) {
        if (shared.blocks[index] != nullptr && release(shared.blocks[index]) != Release::released) return 7;
    }
    trim();
    for (const PageSeen& seen : pages) {
        if (slice_heads(seen.book)[seen.head].load() != 0) return 8; // a page was not given back
    }
    // And the allocator still serves the class.
    void* const again = allocate(block_bytes, 16);
    if (again == nullptr || release(again) != Release::released) return 9;
    return 0;
}

// ---- the search ---------------------------------------------------------------------

struct Outcome final {
    int status{0};
    std::vector<Decision> trace{};
};

// Runs one schedule in a child process and reads back its trace.
[[nodiscard]] Outcome run_in_child(const Scenario& scenario, const std::vector<int>& prefix) {
    Outcome outcome{};
    int ends[2] = {0, 0};
    if (::pipe(ends) != 0) {
        outcome.status = 100;
        return outcome;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        static_cast<void>(::close(ends[0]));
        static_cast<void>(::alarm(30));
        std::vector<Decision> trace{};
        const int result = run_schedule(scenario, prefix, trace);
        for (const Decision& decision : trace) {
            const unsigned char bytes[3] = {static_cast<unsigned char>(decision.rank),
                                            static_cast<unsigned char>(decision.choices),
                                            static_cast<unsigned char>(decision.forced ? 1 : 0)};
            if (::write(ends[1], bytes, sizeof(bytes)) != static_cast<ssize_t>(sizeof(bytes))) ::_exit(101);
        }
        ::_exit(result);
    }
    static_cast<void>(::close(ends[1]));
    unsigned char bytes[3] = {0, 0, 0};
    while (::read(ends[0], bytes, sizeof(bytes)) == static_cast<ssize_t>(sizeof(bytes))) {
        outcome.trace.push_back(Decision{.rank = bytes[0], .choices = bytes[1], .forced = bytes[2] != 0});
    }
    static_cast<void>(::close(ends[0]));
    int wait_status = 0;
    static_cast<void>(::waitpid(child, &wait_status, 0));
    outcome.status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : 200 + WTERMSIG(wait_status);
    return outcome;
}

[[nodiscard]] const char* meaning(const int code) {
    if (code == 4) return "deadlock: every unfinished thread waits for a lock";
    if (code == 6) return "a release the scenario is entitled to was refused, or an allocation failed";
    if (code == 10) return "two live blocks overlap";
    if (code == 7) return "the main thread's release of a remaining block was refused";
    if (code == 8) return "a page was not given back after every block was released: a lost release";
    if (code == 9) return "the allocator no longer serves the class";
    if (code >= 200) return "the run was stopped by a signal (an allocator check, or the 30 s alarm)";
    return "the checker itself failed";
}

void report_failure(const char* const name, const Outcome& outcome, const std::vector<int>& prefix) {
    std::printf("FAILED: %s: %s (status %d)\n  schedule:", name, meaning(outcome.status), outcome.status);
    for (const int rank : prefix) std::printf(" %d", rank);
    std::printf("\n");
}

// Every schedule with at most `budget` forced switches that begins with
// `root`, depth first: after a run, the next schedule changes the deepest
// decision after the root that has an untried choice within the budget.
// With an empty root this is the whole search. `run` runs one schedule;
// `seen` is told of each run. False when a run failed.
template <class Run, class Seen>
[[nodiscard]] bool explore_from(const char* const name, Run& run, const std::vector<int>& root, const int budget,
                                Seen& seen) {
    std::vector<int> prefix = root;
    for (;;) {
        const Outcome outcome = run(prefix);
        seen(outcome);
        if (outcome.status != 0) {
            report_failure(name, outcome, prefix);
            return false;
        }
        const std::vector<Decision>& trace = outcome.trace;
        // Forced switches made before each decision.
        std::vector<int> forced_before(trace.size() + 1, 0);
        for (usize index = 0; index < trace.size(); ++index) {
            const bool costs = trace[index].forced && trace[index].rank != 0;
            forced_before[index + 1] = forced_before[index] + (costs ? 1 : 0);
        }
        bool found = false;
        for (usize index = trace.size(); index > root.size() && !found; --index) {
            const Decision& decision = trace[index - 1];
            if (decision.rank + 1 >= decision.choices) continue;
            // Moving off rank 0 is a forced switch when the last thread could go on.
            const int cost = decision.forced ? 1 : 0;
            if (forced_before[index - 1] + cost > budget) continue;
            prefix.clear();
            for (usize kept = 0; kept + 1 < index; ++kept) prefix.push_back(trace[kept].rank);
            prefix.push_back(decision.rank + 1);
            found = true;
        }
        if (!found) return true;
    }
}

// The schedules of explore_from(root), dealt out to shards `depth` levels
// down (the items are numbered from `item`, which moves past these). The
// root's own first schedule is one item; each subtree a decision after the
// root reaches by a rank r > 0, with the earlier decisions as the first
// schedule took them, is the rest, split again at depth - 1, and at depth 0
// a whole subtree is one item. A shard runs the first schedule of every
// subtree it splits, owned or not, for the trace that names the subtrees
// below. `seen` is told of each schedule the shard owns. False when a run
// failed.
// How many levels of subtrees the shards' items are dealt out over.
constexpr int dealing_depth = 2;

template <class Run, class Seen>
[[nodiscard]] bool explore_dealt(const char* const name, Run& run, const std::vector<int>& root, const int budget, const int depth,
                                 const stxlib_tests::Shard& shard, unsigned long long& item, Seen& seen) {
    if (depth == 0) {
        const bool owned = shard.owns(item);
        item = item + 1;
        const bool result = !owned || explore_from(name, run, root, budget, seen);
        return result;
    }
    const Outcome base = run(root);
    const bool owns_first = shard.owns(item);
    item = item + 1;
    if (owns_first) seen(base);
    if (base.status != 0) {
        report_failure(name, base, root);
        return false;
    }
    const std::vector<Decision>& trace = base.trace;
    // Forced switches made before each decision (only the root's can cost:
    // the first schedule takes rank 0 after it).
    std::vector<int> forced_before(trace.size() + 1, 0);
    for (usize index = 0; index < trace.size(); ++index) {
        const bool costs = trace[index].forced && trace[index].rank != 0;
        forced_before[index + 1] = forced_before[index] + (costs ? 1 : 0);
    }
    for (usize at = root.size(); at < trace.size(); ++at) {
        const Decision& decision = trace[at];
        // Moving off rank 0 is a forced switch when the last thread could go on.
        const int cost = decision.forced ? 1 : 0;
        if (forced_before[at] + cost > budget) continue;
        for (int rank = 1; rank < decision.choices; ++rank) {
            std::vector<int> child{};
            for (usize kept = 0; kept < at; ++kept) child.push_back(trace[kept].rank);
            child.push_back(rank);
            if (!explore_dealt(name, run, child, budget, depth - 1, shard, item, seen)) return false;
        }
    }
    return true;
}

// Shard `shard`'s part of the whole search of one scenario, dealt out
// `depth` levels down (explore_dealt; depth 1 deals the (p, r) subtrees).
template <class Run, class Seen>
[[nodiscard]] bool explore_shard(const char* const name, Run& run, const int budget, const int depth,
                                 const stxlib_tests::Shard& shard, unsigned long long& item, Seen& seen) {
    const bool result = explore_dealt(name, run, std::vector<int>{}, budget, depth, shard, item, seen);
    return result;
}

// Runs a schedule of `scenario` in a child process.
struct InChild final {
    const Scenario& scenario;

    [[nodiscard]] Outcome operator()(const std::vector<int>& prefix) const {
        const Outcome outcome = run_in_child(scenario, prefix);
        return outcome;
    }
};

// Counts the schedules run.
struct RunsCounted final {
    usize& runs;

    void operator()(const Outcome& outcome) const {
        static_cast<void>(outcome);
        runs = runs + 1;
    }
};

// ---- the partition check -------------------------------------------------------------

// A made-up scheduler: a decision tree in which each run's decisions (how
// many, the choices at each, which are forced) follow from the ranks taken
// so far, as the checker's runs follow from their schedules.
struct MadeUpTree final {
    unsigned long long seed{0};

    [[nodiscard]] static unsigned long long mixed(unsigned long long value) {
        value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
        const unsigned long long result = value ^ (value >> 31U);
        return result;
    }

    [[nodiscard]] Outcome operator()(const std::vector<int>& prefix) const {
        Outcome outcome{};
        unsigned long long path = mixed(seed);
        // Between 3 and 10 decisions, as the ranks taken so far decide.
        for (usize decision = 0; decision < 10; ++decision) {
            if (decision >= 3 && mixed(path ^ 0x5DEECE66DULL) % 6U == 0) break;
            const unsigned long long word = mixed(path + decision);
            const int choices = word % 5U == 0 ? 1 : (word % 7U == 0 ? 3 : 2);
            const int rank = decision < prefix.size() ? prefix[decision] : 0;
            if (rank >= choices) {
                outcome.status = 5;
                return outcome;
            }
            // Mostly forced, as the checker's decisions are (all but its first).
            const bool forced = ((word >> 8U) & 3U) != 0;
            outcome.trace.push_back(Decision{.rank = rank, .choices = choices, .forced = forced});
            path = mixed(path ^ static_cast<unsigned long long>(rank + 1) * 0x9E3779B97F4A7C15ULL);
        }
        return outcome;
    }
};

// Notes each schedule run, as its ranks after the scenario's number.
struct SchedulesSeen final {
    std::vector<std::vector<int>>& schedules;
    int scenario{0};

    void operator()(const Outcome& outcome) const {
        std::vector<int> ranks{scenario};
        for (const Decision& decision : outcome.trace) ranks.push_back(decision.rank);
        schedules.push_back(ranks);
    }
};

// For made-up scenarios, budgets 0 to 3, dealing depths 1 to 3 and shard
// counts 1 to 8 and 13: the shards together run exactly the schedules the
// whole search runs, each once.
[[nodiscard]] int check_shards() {
    usize checked = 0;
    usize failures = 0;
    constexpr usize scenarios_made = 4;
    for (unsigned long long seed = 1; seed <= 12; ++seed) {
        for (int budget = 0; budget <= 3; ++budget) {
            std::vector<std::vector<int>> whole{};
            for (usize scenario = 0; scenario < scenarios_made; ++scenario) {
                MadeUpTree tree{.seed = seed * 131 + scenario};
                SchedulesSeen seen{.schedules = whole, .scenario = static_cast<int>(scenario)};
                if (!explore_from("made up", tree, std::vector<int>{}, budget, seen)) failures = failures + 1;
            }
            std::sort(whole.begin(), whole.end());
            const unsigned long long counts[] = {1, 2, 3, 4, 5, 6, 7, 8, 13};
            for (int depth = 1; depth <= 3; ++depth) {
                for (const unsigned long long count : counts) {
                    std::vector<std::vector<int>> parts{};
                    for (unsigned long long index = 0; index < count; ++index) {
                        const stxlib_tests::Shard shard{index, count};
                        unsigned long long item = 0;
                        for (usize scenario = 0; scenario < scenarios_made; ++scenario) {
                            MadeUpTree tree{.seed = seed * 131 + scenario};
                            SchedulesSeen seen{.schedules = parts, .scenario = static_cast<int>(scenario)};
                            if (!explore_shard("made up", tree, budget, depth, shard, item, seen)) failures = failures + 1;
                        }
                    }
                    std::sort(parts.begin(), parts.end());
                    // Equal sorted lists: the same schedules, each as often as the
                    // whole search runs it (once: the whole search has no repeats).
                    const bool repeats = std::adjacent_find(whole.begin(), whole.end()) != whole.end();
                    if (parts != whole || repeats) {
                        std::printf("FAILED: seed %llu, budget %d, depth %d, %llu shards: %zu schedules in the shards, %zu in the "
                                    "whole search%s\n",
                                    seed, budget, depth, count, parts.size(), whole.size(), repeats ? " (with repeats)" : "");
                        failures = failures + 1;
                    }
                    checked = checked + 1;
                }
            }
        }
    }
    std::printf("stx_minmallocpp interleaving shards: %zu partitions checked, %zu failed\n", checked, failures);
    const int status = failures == 0 ? 0 : 1;
    return status;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--check-shards") == 0) return check_shards();
    // Every schedule runs its steps on threads.
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp_interleave: every schedule")) return 0;
    stxlib_tests::Shard shard{};
    if (!stxlib_tests::shard_from_arguments(argc, argv, shard)) {
        std::fprintf(stderr, "usage: stxlib_stx_minmallocpp_interleave [preemptions] [--shard K/N]\n");
        return 2;
    }
    // The positional arguments, without `--shard K/N`.
    std::vector<const char*> given{};
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--shard") == 0) {
            index = index + 1;
            continue;
        }
        given.push_back(argv[index]);
    }
    const int budget = !given.empty() ? std::atoi(given[0]) : 2;
    if (given.size() > 1) {
        // One schedule, in this process.
        const usize which = static_cast<usize>(std::atoi(given[1]));
        if (which >= scenario_count) return 2;
        std::vector<int> prefix{};
        for (usize index = 2; index < given.size(); ++index) prefix.push_back(std::atoi(given[index]));
        std::vector<Decision> trace{};
        const int result = run_schedule(scenarios[which], prefix, trace);
        std::printf("%s: status %d after %zu decisions\n", scenarios[which].name, result, trace.size());
        return result;
    }
    bool all_passed = true;
    usize total = 0;
    unsigned long long item = 0;
    for (usize index = 0; index < scenario_count; ++index) {
        const Scenario& scenario = scenarios[index];
        usize runs = 0;
        InChild run{.scenario = scenario};
        RunsCounted seen{.runs = runs};
        const bool passed = explore_shard(scenario.name, run, budget, dealing_depth, shard, item, seen);
        std::printf("%-44s %8zu schedules: %s\n", scenario.name, runs, passed ? "pass" : "FAIL");
        total = total + runs;
        if (!passed) all_passed = false;
    }
    std::printf("stx_minmallocpp interleavings, up to %d forced switches, shard %llu/%llu: %zu schedules, %s\n", budget,
                shard.index, shard.count, total, all_passed ? "all pass" : "FAILED");
    const int exit_code = all_passed ? 0 : 1;
    return exit_code;
}
