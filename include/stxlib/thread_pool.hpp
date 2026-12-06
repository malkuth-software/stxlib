#pragma once

// The owner's threadpool_atomic_fast algorithm as an owner type (part of
// Capability::threads). Ported from stx_auxlib's
// include/stx_auxlib/thread_pool.hpp and src/hosted/thread_pool.cpp at
// b6e330a, which keep the C reference's (stx_auxlib
// tests/reference/atomic_pool.c) algorithm, memory orders and lock order.
// Workers claim tickets from one atomic counter in blocks sized to the
// batch; the caller blocks until the batch finishes (run) or until it waits
// (begin and wait).
//
// Ownership: create returns the only owner. Moving transfers the workers and
// leaves the source empty; every call on an empty pool fails with
// invalid_argument and PoolFailure::empty_pool (thread_count() is 0,
// is_worker() false). Destruction stops and joins every worker. It must not
// overlap another call on the pool, and an asynchronous batch must be
// finished by wait first: destroying a pool with a batch open is a defect
// that fails fast (it would deadlock), as is calling begin or run again on
// the thread that holds an open batch (audit A, C6). The pool's state is a block of STXlib's
// allocator, which every module shares (memory.hpp).
//
// Execution: batches are serialized. run returns after every task of the
// batch has finished. A batch of at most thread_count() * 64 tasks, and
// every batch of a one-thread pool, runs on the calling thread in index
// order; larger batches run on the workers only, in no fixed order of running
// (only the claim order below is fixed). begin
// always uses the workers, including for one task.
//
// Claim order (a contract: GUI.Forms' begin_shared crew depends on it,
// proofs/genmc/gui_forms_core_decode_crew.c in GUI.Forms): on the workers,
// a batch's tasks are claimed highest index first. The batch's last task is
// the first one claimed, alone, and the worker that claims it runs it at
// once; every other task is claimed only after every task above it. So a
// batch may put a task that others wait for last, and those others never
// hold every worker while it is unclaimed. A change to this order breaks
// that batch silently: thread_pool_tests' claim_order and run_worker's
// check guard it.
//
// The thread that called begin must call wait; wait on another thread while that batch is open is
// refused (PoolFailure::not_batch_owner) and leaves the batch open. Tasks
// stay borrowed until run or wait returns. A task must not call into its
// own pool: run, begin and wait called on one of the pool's workers are
// refused (PoolFailure::called_from_worker); run, begin or destruction from
// a task that run is running on the calling thread fails fast
// (PoolFailure::batch_still_open), since the caller holds the pool.
// POSIX thread cancellation is held off during run, from begin until wait
// returns, and on the workers (threads.hpp, "POSIX thread cancellation").
//
// Reductions (STXlib's floating-point discipline, F5 = 1, 2026-11-13): a
// reduction STXlib spreads over a pool partitions its terms into fixed
// chunks of 4096, never by thread count; each chunk reduces in the fixed
// lane order, and the chunk results combine in chunk-index order on the
// calling thread (src/core/float_reduce.hpp states the shape). The pool's
// unspecified task order and its thread count then change the speed of a
// reduction, never its bits. A consumer's own reductions are its to order.
//
// Validation happens before any task runs: an empty run succeeds; an empty
// begin, a batch of more than 2^32 - 1 tasks, or a task without a function
// is refused and runs nothing.
//
// Changes from stx_auxlib: results are OperationStatus and OperationResult (PoolResult's
// invalid_argument and invalid_task become invalid_argument with a
// PoolFailure code; allocation_failed becomes out_of_memory; a thread the
// host refuses at creation is limit_exceeded with the host's code). The
// workers and locks are STXlib's Thread, Mutex and ConditionVariable
// (threads.hpp), so a failed lock is a defect that fails fast, as in
// threads.hpp, where stx_auxlib returned PoolResult::system_error.

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

// One unit of work. `function` must return normally (it is noexcept: an
// exception on a worker ends the process). `argument` is borrowed until the
// batch that holds the task finishes. Early exits (AGENTS.md): no longjmp
// out of a task and no thread exit or cancellation inside one. A task that
// does not return leaves its batch unfinished for ever, and one run on the
// caller of run holds the pool's run lock while it runs.
struct PoolTask final {
    void (*function)(void* argument) noexcept {nullptr};
    void* argument{nullptr};
};

// The record's code when the pool refuses a call (kind invalid_argument).
enum class PoolFailure : u32 {
    empty_pool = 1,            // a moved-from or default pool
    zero_threads = 2,          // create(0)
    empty_batch = 3,           // begin with no task
    too_many_tasks = 4,        // more than 2^32 - 1 tasks
    task_without_function = 5, // a task whose function is null
    called_from_worker = 6,    // run, begin or wait on one of the pool's workers
    too_many_threads = 7,      // create above maximum_pool_threads
    batch_still_open = 8,      // (fails fast) destroy, begin or run with this thread's batch open,
                               // or from a task run on the caller (its own pool)
    not_batch_owner = 9,       // wait on a thread other than begin's while that batch is open
};

// The most worker threads one pool holds. A bound of STXlib's (audit A,
// C7): each worker reserves a stack (4 MiB by default, threads.hpp), and
// the pool's thread table is sized from the count.
inline constexpr u32 maximum_pool_threads = 4096;

// A fixed set of worker threads that run batches of PoolTask.
// ic: stxlib::AtomicPool: generated from include/stxlib/thread_pool.ic.toml by tools/ic_declarations.py; edit the
// ic: declaration, not these lines. States: empty (initial), idle, open. Thread: owner, unless a call says otherwise.
class AtomicPool final {
public:
    // thread_count must be 1 to maximum_pool_threads.
    // ic: Requires thread_count != 0, else failure invalid_argument (zero_threads), unchanged. Requires thread_count <=
    // ic: maximum_pool_threads, else failure invalid_argument (too_many_threads), unchanged. Fails out_of_memory (the
    // ic: pool's state or its thread table), unchanged; limit_exceeded (the host refuses a worker thread), unchanged.
    // ic: Thread: any. Returns AtomicPool in idle, owned by the caller.
    [[nodiscard]] static OperationResult<AtomicPool> create(u32 thread_count) noexcept;
    AtomicPool() noexcept = default;
    ~AtomicPool();
    AtomicPool(const AtomicPool&) = delete;
    AtomicPool& operator=(const AtomicPool&) = delete;
    AtomicPool(AtomicPool&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }
    // Destroys this pool's workers first, as the destructor does.
    AtomicPool& operator=(AtomicPool&& other) noexcept;

    [[nodiscard]] u32 thread_count() const noexcept;
    // ic: Admitted in idle. In empty: failure invalid_argument (empty_pool), unchanged. In open: requirement,
    // ic: unchanged. Requires task_count <= task_limit, else failure invalid_argument (too_many_tasks), unchanged.
    // ic: Fails invalid_argument (task_without_function: a task whose function is null; no task runs), unchanged.
    [[nodiscard]] OperationStatus run(View<PoolTask> tasks) noexcept;
    // ic: Admitted in idle; then open. In empty: failure invalid_argument (empty_pool), unchanged. In open:
    // ic: requirement, unchanged. Requires task_count != 0, else failure invalid_argument (empty_batch), unchanged.
    // ic: Requires task_count <= task_limit, else failure invalid_argument (too_many_tasks), unchanged. Fails
    // ic: invalid_argument (task_without_function: a task whose function is null; no task runs), unchanged.
    [[nodiscard]] OperationStatus begin(View<PoolTask> tasks) noexcept;
    // ic: Admitted in idle, open; then idle. In empty: failure invalid_argument (empty_pool), unchanged.
    [[nodiscard]] OperationStatus wait() noexcept;
    // True on one of this pool's worker threads.
    [[nodiscard]] bool is_worker() const noexcept;

    // The workers' shared state, defined in src/core/thread_pool.cpp.
    struct State;

private:
    explicit AtomicPool(State* const state) noexcept : state_(state) {}
    State* state_{nullptr};
};

} // namespace stxlib
