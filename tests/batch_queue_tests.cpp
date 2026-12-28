// Tests of the batch work lists (include/stxlib/detail/batch_list.hpp and
// batch_queue.hpp; owner, 2026-12-05). BatchList: take() hands over what
// was pushed, in order; pushes during a walk land in the next batch and
// never move the batch being walked; reserve() makes a push cycle
// allocation-free; a refused push leaves the list as it was. BatchQueue:
// single-threaded order and recycling, then stress runs with producers on
// threads racing the consumer's detaches and its close (run under
// ThreadSanitizer in the TSan tree). The queue's handoff is model-checked
// (proofs/genmc/stxlib_batch_queue.c, RC11 and IMM); the stress runs are
// evidence of likely defects only.

#include "stxlib/detail/batch_list.hpp"
#include "stxlib/detail/batch_queue.hpp"
#include "stxlib/detail/vocabulary_allocation.hpp"
#include "stxlib/threads.hpp"

#include "test_support.hpp"
#include "threads_available.hpp"

#include <atomic>
#include <utility>
#include <vector>

namespace {

using stxlib::JoinResult;
using stxlib::OperationResult;
using stxlib::StopSignal;
using stxlib::Thread;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;
using stxlib::detail::BatchList;
using stxlib::detail::BatchPush;
using stxlib::detail::BatchQueue;

Thread start_or_fail(const Thread::Entry entry, void* const context) {
    OperationResult<Thread> started = Thread::start(entry, context);
    CHECK(started.succeeded());
    if (started.failed()) return Thread();
    Thread result = std::move(started).take_value();
    return result;
}

// ---- BatchList -------------------------------------------------------------------------

void list_take_in_order() {
    BatchList<u32> list{};
    CHECK(list.empty());
    CHECK(list.take().count() == 0);
    for (u32 value = 1; value <= 5; ++value) CHECK(list.push_copy(value).succeeded());
    CHECK(!list.empty());
    CHECK(list.pending_count() == 5);
    const View<u32> batch = list.take();
    CHECK(list.empty());
    CHECK(batch.count() == 5);
    bool ordered = batch.count() == 5;
    for (usize at = 0; at < batch.count(); ++at) ordered = ordered && batch[at] == static_cast<u32>(at + 1);
    CHECK(ordered);
    CHECK(list.take().count() == 0);
}

// The H1 shape: work that adds work while its batch is walked. The walk's
// batch never moves; the added work is the next round's.
void list_drain_in_rounds() {
    BatchList<u32> list{};
    CHECK(list.push_copy(3).succeeded());
    u64 rounds = 0;
    u64 done = 0;
    bool batches_stable = true;
    while (!list.empty()) {
        const View<u32> batch = list.take();
        const u32* const first = batch.count() > 0 ? &batch[0] : nullptr;
        for (usize at = 0; at < batch.count(); ++at) {
            const u32 value = batch[at];
            // Each value v > 0 lists v copies of v - 1: enough pushes to grow
            // the incoming buffer several times during the walk.
            for (u32 copy = 0; copy < value; ++copy) CHECK(list.push_copy(value - 1).succeeded());
            batches_stable = batches_stable && &batch[0] == first;
            ++done;
        }
        ++rounds;
    }
    CHECK(batches_stable);
    // 3 -> 3 x 2 -> 6 x 1 -> 6 x 0: four rounds, 1 + 3 + 6 + 6 items.
    CHECK(rounds == 4);
    CHECK(done == 16);
}

// The same work drained by front() and pop_front(): one loop drains every
// round; an element left unpopped (work that failed) is the front again.
void list_front_drains_in_rounds() {
    BatchList<u32> list{};
    CHECK(list.front() == nullptr);
    CHECK(list.push_copy(3).succeeded());
    u64 done = 0;
    u64 sum = 0;
    bool retried = false;
    while (const u32* const next = list.front()) {
        const u32 value = *next;
        if (value == 1 && !retried) {
            // The first 1 fails once: left unpopped, it comes back first.
            retried = true;
            CHECK(list.front() == next);
            continue;
        }
        for (u32 copy = 0; copy < value; ++copy) CHECK(list.push_copy(value - 1).succeeded());
        // A push never moves the front.
        CHECK(list.front() == next);
        sum += value;
        ++done;
        list.pop_front(next);
    }
    CHECK(retried);
    CHECK(done == 16);
    CHECK(sum == 3 + 3 * 2 + 6 * 1);
    CHECK(list.empty());
}

// A pop names its front, so the class of a second pop skipping an element
// cannot happen: popping one front twice, or a front of an ended batch,
// pops nothing.
void list_pop_names_its_front() {
    BatchList<u32> list{};
    CHECK(list.push_copy(1).succeeded());
    CHECK(list.push_copy(2).succeeded());
    const u32* const first = list.front();
    CHECK(first != nullptr && *first == 1);
    list.pop_front(first);
    list.pop_front(first);
    const u32* const second = list.front();
    CHECK(second != nullptr && *second == 2);
    CHECK(list.push_copy(3).succeeded());
    // take() hands over [3] and ends the batch [1, 2]: a pop of its front
    // pops nothing of the new one.
    const View<u32> taken = list.take();
    CHECK(taken.count() == 1 && taken[0] == 3);
    list.pop_front(second);
    CHECK(list.front() == nullptr);
    CHECK(list.push_copy(4).succeeded());
    const u32* const fourth = list.front();
    CHECK(fourth != nullptr && *fourth == 4);
    list.pop_front(fourth);
    CHECK(list.front() == nullptr);
    CHECK(list.empty());
}

// reserve_incoming grows only the incoming buffer: callable while a batch
// is read, which keeps its place.
void list_reserve_incoming_keeps_the_batch() {
    BatchList<u32> list{};
    for (u32 value = 0; value < 3; ++value) CHECK(list.push_copy(value).succeeded());
    const View<u32> batch = list.take();
    const u32* const first = &batch[0];
    CHECK(list.reserve_incoming(1024).succeeded());
    CHECK(&batch[0] == first);
    CHECK(batch[2] == 2);
}

void list_reserved_cycle_allocates_nothing() {
    BatchList<u32> list{};
    CHECK(list.reserve(64).succeeded());
    CHECK(list.capacity() >= 64);
    const u64 before = stxlib::detail::vocabulary_allocations_granted();
    for (u32 cycle = 0; cycle < 100; ++cycle) {
        for (u32 value = 0; value < 64; ++value) CHECK(list.push_copy(value).succeeded());
        CHECK(list.take().count() == 64);
    }
    CHECK(stxlib::detail::vocabulary_allocations_granted() == before);
}

void list_refused_push_changes_nothing() {
    BatchList<u32> list{};
    // capacity() is the smaller buffer's, so both are reserved alike first:
    // filling to it then fills the incoming buffer, and the next push must
    // grow. (Without the reserve the draining buffer has none, capacity()
    // is 0, and the push under test found room and allocated nothing.)
    CHECK(list.reserve(8).succeeded());
    while (list.pending_count() < list.capacity()) CHECK(list.push_copy(7).succeeded());
    const usize pending = list.pending_count();
    CHECK(pending == list.capacity() && pending >= 8);
    stxlib::detail::arm_vocabulary_refusals(0);
    const stxlib::OperationStatus refused = list.push_copy(8);
    stxlib::detail::disarm_vocabulary_refusals();
    CHECK(refused.failed());
    CHECK(list.pending_count() == pending);
    const View<u32> batch = list.take();
    bool unchanged = batch.count() == pending;
    for (usize at = 0; at < batch.count(); ++at) unchanged = unchanged && batch[at] == 7;
    CHECK(unchanged);
}

void list_discards() {
    BatchList<u32> list{};
    CHECK(list.push_copy(1).succeeded());
    list.discard_pending();
    CHECK(list.empty());
    CHECK(list.push_copy(2).succeeded());
    CHECK(list.take().count() == 1);
    list.discard_batch();
    CHECK(list.take().count() == 0);
}

// ---- BatchQueue, one thread -------------------------------------------------------------

struct Item final {
    Item* batch_next{};
    u32 producer{};
    u32 sequence{};
    u32 payload{};
};

void queue_order_and_empty() {
    BatchQueue<Item> queue{};
    CHECK(queue.empty());
    BatchQueue<Item>::Batch none = queue.take();
    CHECK(none.exhausted());
    CHECK(none.next() == nullptr);
    Item items[4]{};
    for (u32 at = 0; at < 4; ++at) {
        items[at].sequence = at;
        const BatchPush pushed = queue.push(items[at]);
        CHECK(pushed == (at == 0 ? BatchPush::first : BatchPush::behind));
    }
    CHECK(!queue.empty());
    BatchQueue<Item>::Batch batch = queue.take();
    CHECK(queue.empty());
    bool ordered = true;
    for (u32 at = 0; at < 4; ++at) {
        Item* const item = batch.next();
        ordered = ordered && item == &items[at] && (*item).batch_next == nullptr;
    }
    CHECK(ordered);
    CHECK(batch.next() == nullptr);
    // Handed back: each node may be pushed again.
    CHECK(queue.push(items[2]) == BatchPush::first);
    BatchQueue<Item>::Batch again = queue.take();
    CHECK(again.next() == &items[2]);
    CHECK(again.exhausted());
    // Closed: what was queued is handed over, and every later push refuses.
    CHECK(queue.push(items[0]) == BatchPush::first);
    CHECK(!queue.closed());
    BatchQueue<Item>::Batch last = queue.close();
    CHECK(last.next() == &items[0]);
    CHECK(last.exhausted());
    CHECK(queue.closed());
    CHECK(queue.empty());
    CHECK(queue.push(items[1]) == BatchPush::closed);
    CHECK(items[1].batch_next == nullptr);
    CHECK(queue.take().exhausted());
    CHECK(queue.close().exhausted());
    CHECK(queue.closed());
}

// A node pushed while it is the queue's (queued, or held in a taken batch
// not yet handed back) is refused, in this queue or another: the class
// hunted is a node linked twice (a self-loop, a lost tail, a consumer that
// spins), which an implicit "linked or free" link let through.
void queue_refuses_a_queued_node() {
    BatchQueue<Item> queue{};
    BatchQueue<Item> other{};
    Item items[3]{};
    CHECK(queue.push(items[0]) == BatchPush::first);
    CHECK(queue.push(items[1]) == BatchPush::behind);
    CHECK(queue.push(items[0]) == BatchPush::queued_already);
    CHECK(queue.push(items[1]) == BatchPush::queued_already);
    CHECK(other.push(items[1]) == BatchPush::queued_already);
    CHECK(queue.push(items[2]) == BatchPush::behind);
    BatchQueue<Item>::Batch batch = queue.take();
    // Taken, not handed back yet: still the queue's.
    CHECK(queue.push(items[2]) == BatchPush::queued_already);
    CHECK(batch.next() == &items[0]);
    CHECK(batch.next() == &items[1]);
    // Handed back: the caller's again.
    CHECK(queue.push(items[0]) == BatchPush::first);
    CHECK(batch.next() == &items[2]);
    CHECK(batch.next() == nullptr);
    BatchQueue<Item>::Batch rest = queue.take();
    CHECK(rest.next() == &items[0]);
    CHECK(rest.exhausted());
    // A refused push of a closed queue leaves the node free.
    static_cast<void>(other.close());
    CHECK(other.push(items[0]) == BatchPush::closed);
    CHECK(queue.push(items[0]) == BatchPush::first);
    static_cast<void>(queue.close());
}

// ---- BatchQueue, producers on threads ----------------------------------------------------

constexpr u32 producer_count = 4;
constexpr u32 items_per_producer = 20000;

struct Stress final {
    BatchQueue<Item> queue{};
    std::vector<Item> items = std::vector<Item>(producer_count * items_per_producer);
    std::atomic<u32> next_producer{0};
    std::atomic<bool> producers_done{false};
};

void produce(const StopSignal&, void* const context) noexcept {
    Stress& stress = *static_cast<Stress*>(context);
    const u32 producer = stress.next_producer.fetch_add(1, std::memory_order_relaxed);
    for (u32 sequence = 0; sequence < items_per_producer; ++sequence) {
        Item& item = stress.items[producer * items_per_producer + sequence];
        item.producer = producer;
        item.sequence = sequence;
        item.payload = producer * 1000003U + sequence;
        static_cast<void>(stress.queue.push(item));
    }
}

// The consumer: takes until the producers are done, then once more (every
// push happened before the join that set the flag). Each item once, intact,
// and each producer's items in its push order.
struct Received final {
    std::vector<u32> next_sequence = std::vector<u32>(producer_count, 0);
    u64 total{};
    u64 batches{};
    bool intact{true};
    bool ordered{true};
};

void receive(BatchQueue<Item>::Batch batch, Received& received) {
    ++received.batches;
    while (Item* const item = batch.next()) {
        received.intact = received.intact && (*item).producer < producer_count &&
                          (*item).payload == (*item).producer * 1000003U + (*item).sequence;
        if ((*item).producer < producer_count) {
            received.ordered = received.ordered && (*item).sequence == received.next_sequence[(*item).producer];
            received.next_sequence[(*item).producer] = (*item).sequence + 1;
        }
        ++received.total;
    }
}

struct Consumer final {
    Stress* stress{};
    Received received{};
};

void consume(const StopSignal&, void* const context) noexcept {
    Consumer& consumer = *static_cast<Consumer*>(context);
    Stress& stress = *consumer.stress;
    while (!stress.producers_done.load(std::memory_order_acquire)) receive(stress.queue.take(), consumer.received);
    receive(stress.queue.take(), consumer.received);
}

void queue_stress() {
    if (stxlib_tests::skipped_without_threads("batch_queue: queue_stress")) return;
    Stress stress{};
    Consumer consumer{&stress, {}};
    Thread consumer_thread = start_or_fail(consume, &consumer);
    std::vector<Thread> producers{};
    for (u32 at = 0; at < producer_count; ++at) producers.push_back(start_or_fail(produce, &stress));
    // stxc-wait: join each producer pushes a fixed count and returns
    for (Thread& producer : producers) CHECK(producer.join() == JoinResult::joined);
    stress.producers_done.store(true, std::memory_order_release);
    // stxc-wait: join the consumer returns once producers_done is set, above
    CHECK(consumer_thread.join() == JoinResult::joined);
    CHECK(consumer.received.total == u64{producer_count} * items_per_producer);
    CHECK(consumer.received.intact);
    CHECK(consumer.received.ordered);
    CHECK(stress.queue.empty());
}

// Producers racing a close (the class "a push stranded by the close"):
// every push either placed its node, which the consumer receives once, by a
// take or by the close, or was refused, and the consumer never receives a
// refused node.
struct CloseRace final {
    BatchQueue<Item> queue{};
    std::vector<Item> items = std::vector<Item>(producer_count * items_per_producer);
    std::atomic<u32> next_producer{0};
    std::atomic<u64> placed{0};
    std::atomic<bool> refused_received{false};
};

void produce_until_closed(const StopSignal&, void* const context) noexcept {
    CloseRace& race = *static_cast<CloseRace*>(context);
    const u32 producer = race.next_producer.fetch_add(1, std::memory_order_relaxed);
    for (u32 sequence = 0; sequence < items_per_producer; ++sequence) {
        Item& item = race.items[producer * items_per_producer + sequence];
        item.producer = producer;
        item.sequence = sequence;
        // A refused node is marked before its push, which leaves it the
        // producer's: payload 1 names a placed node, 2 a refused one.
        item.payload = 1U;
        if (race.queue.push(item) == BatchPush::closed) {
            item.payload = 2U;
            continue;
        }
        race.placed.fetch_add(1, std::memory_order_relaxed);
    }
}

u64 count_batch(BatchQueue<Item>::Batch batch, CloseRace& race) {
    u64 count = 0;
    while (Item* const item = batch.next()) {
        if ((*item).payload != 1U) race.refused_received.store(true, std::memory_order_relaxed);
        ++count;
    }
    return count;
}

void queue_close_race() {
    if (stxlib_tests::skipped_without_threads("batch_queue: queue_close_race")) return;
    CloseRace race{};
    std::vector<Thread> producers{};
    for (u32 at = 0; at < producer_count; ++at) producers.push_back(start_or_fail(produce_until_closed, &race));
    u64 received = 0;
    for (u32 round = 0; round < 64; ++round) received += count_batch(race.queue.take(), race);
    received += count_batch(race.queue.close(), race);
    // stxc-wait: join each producer pushes a fixed count, refused or not, and returns
    for (Thread& producer : producers) CHECK(producer.join() == JoinResult::joined);
    received += count_batch(race.queue.take(), race);
    CHECK(received == race.placed.load(std::memory_order_relaxed));
    CHECK(!race.refused_received.load(std::memory_order_relaxed));
    CHECK(race.queue.closed());
}

// Recycling through the caller's pool (the ABA shape in practice): a
// producer pushes a few nodes over and over; the consumer hands each one
// back through a second queue, of which the producer is the one consumer.
constexpr u32 pool_size = 8;
constexpr u32 recycle_rounds = 50000;

struct Recycle final {
    BatchQueue<Item> work{};
    BatchQueue<Item> returned{};
    Item pool[pool_size]{};
    std::atomic<bool> producer_done{false};
    u64 consumed{};
    bool intact{true};
};

void recycle_producer(const StopSignal&, void* const context) noexcept {
    Recycle& recycle = *static_cast<Recycle*>(context);
    std::vector<Item*> free_items{};
    for (Item& item : recycle.pool) free_items.push_back(&item);
    u32 sent = 0;
    while (sent < recycle_rounds) {
        BatchQueue<Item>::Batch back = recycle.returned.take();
        while (Item* const item = back.next()) free_items.push_back(item);
        while (!free_items.empty() && sent < recycle_rounds) {
            Item* const item = free_items.back();
            free_items.pop_back();
            (*item).sequence = sent;
            (*item).payload = sent * 7U + 1U;
            static_cast<void>(recycle.work.push(*item));
            ++sent;
        }
    }
    recycle.producer_done.store(true, std::memory_order_release);
}

void recycle_consumer(const StopSignal&, void* const context) noexcept {
    Recycle& recycle = *static_cast<Recycle*>(context);
    bool last = false;
    while (!last) {
        last = recycle.producer_done.load(std::memory_order_acquire);
        BatchQueue<Item>::Batch batch = recycle.work.take();
        while (Item* const item = batch.next()) {
            recycle.intact = recycle.intact && (*item).payload == (*item).sequence * 7U + 1U;
            ++recycle.consumed;
            static_cast<void>(recycle.returned.push(*item));
        }
    }
}

void queue_recycling() {
    if (stxlib_tests::skipped_without_threads("batch_queue: queue_recycling")) return;
    Recycle recycle{};
    Thread consumer = start_or_fail(recycle_consumer, &recycle);
    Thread producer = start_or_fail(recycle_producer, &recycle);
    // stxc-wait: join the producer sends a fixed count; the consumer returns every node it takes
    CHECK(producer.join() == JoinResult::joined);
    // stxc-wait: join the consumer returns after the take that follows producer_done
    CHECK(consumer.join() == JoinResult::joined);
    CHECK(recycle.consumed == recycle_rounds);
    CHECK(recycle.intact);
}

} // namespace

int main() {
    list_take_in_order();
    list_drain_in_rounds();
    list_front_drains_in_rounds();
    list_pop_names_its_front();
    list_reserve_incoming_keeps_the_batch();
    list_reserved_cycle_allocates_nothing();
    list_refused_push_changes_nothing();
    list_discards();
    queue_order_and_empty();
    queue_refuses_a_queued_node();
    queue_stress();
    queue_close_race();
    queue_recycling();
    return stxlib_tests::finish("batch_queue");
}
