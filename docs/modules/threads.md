# Threads, locks and the atomic pool

Headers: `include/stxlib/threads.hpp`, `include/stxlib/thread_pool.hpp`,
`include/stxlib/atomic_word.hpp`, `include/stxlib/stop_token.hpp`,
`include/stxlib/thread_records.hpp`, `include/stxlib/thread_safety.hpp`.
Namespace: `stxlib`. Capability: `Capability::threads`. Tests:
`tests/threads_tests.cpp`, `tests/thread_pool_tests.cpp`,
`tests/thread_pool_conformance.cpp`, `tests/atomic_word_tests.cpp`,
`tests/locks_tests.cpp`, `tests/stop_token_tests.cpp`,
`tests/thread_records_tests.cpp`.

Threads, mutexes and condition variables with no platform type in the
header, and `AtomicPool`, a fixed set of workers that run batches of tasks.
They replace `std::thread`, `std::mutex` and `std::condition_variable`,
which cannot report a failed start in a build without exceptions.

## When to use what

| Need | Use |
|---|---|
| A long-lived thread with its own job | `Thread::start(entry, context)` |
| Mutual exclusion | `Mutex` with `ScopedLock` (or `UniqueLock`; `MultiLock` for several) |
| Waiting for a condition | `ConditionVariable` with a named predicate |
| A recursive lock, chosen by name | `RecursiveMutex`, `RecursiveLock` |
| Running once | `OnceFlag` |
| Sleeping on one 32-bit word, without a mutex | `AtomicWord` (`wait`, `notify_one`, `notify_all`) |
| A stop request shared by copies | `StopSource`, `StopToken`, `StopCallback` |
| Parallel batches of short tasks | `AtomicPool` |
| Per-thread state without a `thread_local` destructor | thread records (`thread_records.hpp`) |

## Guarantees

- **Stacks.** Every thread's stack size is STXlib's, the same on every
  host: the caller's, or 4 MiB (`default_thread_stack_bytes`); never the
  host's default. Sizes from 256 KiB to 1 GiB, rounded up to the page size,
  with a guard page below.
- **Failure.** Starting a thread can fail for lack of resources and reports
  it (`OperationResult<Thread>`). Failures a correct program cannot see (a
  host error in a lock, unlock or wait) are defects and fail fast. Locking a
  `Mutex` the thread already holds, or unlocking one it does not, is a
  defect, trapped in check builds (`STXLIB_LOCK_CHECKS`: Debug and sanitizer
  builds).
- **Waits cannot miss.** Every condition wait takes a named predicate
  (a function, not a lambda), checked under the lock before every sleep, so
  a wait cannot miss a notification or return on a spurious wake.
- **Identity.** Each thread gets a distinct `ThreadIdentity` on first use,
  never reused, from one process-wide issuer.
- **Cancellation.** STXlib acts on a POSIX cancellation only outside its
  locked sections; inside them it is held off until the next cancellation
  point after the section.
- **Thread-safety analysis.** Under Clang, `thread_safety.hpp`'s marks let
  the compiler prove which lock guards which data; with
  `STXLIB_THREAD_SAFETY` on (the default under Clang) an unguarded access
  does not compile.

## The atomic pool

`AtomicPool::create(thread_count)` starts 1 to `maximum_pool_threads` (4096)
workers. Workers claim tickets from one atomic counter in blocks sized to
the batch.

- `run(tasks)` returns once every task has finished. A batch of at most
  `thread_count() * 64` tasks, and every batch of a one-thread pool, runs on
  the calling thread in index order; larger batches run on the workers in
  unspecified order.
- `begin(tasks)` and `wait()` run a batch asynchronously; the thread that
  called `begin` must call `wait`.
- Batches are serialized. A task must not call into its own pool; such
  calls are refused, or fail fast where the pool would deadlock.
- **Reductions keep their bits.** A reduction STXlib spreads over a pool
  partitions its terms into fixed chunks of 4096, never by thread count,
  and combines the chunk results in chunk order, so the thread count changes
  the speed, never the result.
- Validation runs before any task: an empty batch on `begin`, more than
  2^32 - 1 tasks, or a task without a function is refused and runs nothing.

## Example

```cpp
#include <stxlib/thread_pool.hpp>

void scale_rows(void* argument) noexcept;   // a named function: no lambdas

stxlib::OperationResult<stxlib::AtomicPool> made = stxlib::AtomicPool::create(stxlib::processor_count());
if (made.failed()) return;
stxlib::AtomicPool pool = static_cast<stxlib::OperationResult<stxlib::AtomicPool>&&>(made).take_value();

stxlib::PoolTask tasks[4]{};
for (stxlib::usize band = 0; band < 4; ++band) tasks[band] = stxlib::PoolTask{&scale_rows, &bands[band]};
const stxlib::OperationStatus done = pool.run(stxlib::View<stxlib::PoolTask>(tasks, 4));
```

A condition wait with a named predicate:

```cpp
bool queue_has_work(const void* context) noexcept;

stxlib::ScopedLock lock(queue_mutex);
ready.wait(lock, &queue_has_work, &queue);
```

## Limits

- Windows has no thread cancellation; `is_main_thread` is unsupported on
  Windows and Emscripten.
- In a browser, threads come from a fixed pool of Web Workers:
  `thread_pool_limit()` gives the number, and `Thread::start` fails with
  `limit_exceeded` once all are in use.
- An `AtomicWord` is private to the process; a word in memory shared
  between processes is not supported. Its `fetch_add` and `fetch_sub` wrap.
- Destroying a pool with a batch open fails fast.
