#pragma once

// The I/O loop's one block (docs/dev/io_layer.md, sections 2, 5 and 8): the
// stream and listener records, the mask words, the receive windows, the lane
// slabs and the backend's records, laid out by Loop::create in a single
// allocation and never resized.
//
// Who touches what (section 3):
//   - fields marked "shared" are read and written only with __atomic
//     builtins, by any thread;
//   - fields marked "waiter" belong to the thread serving the loop, except
//     that an adopter (any thread) writes a free slot's waiter fields before
//     it publishes the slot through the adopted mask (release; the waiter
//     takes it with acquire);
//   - a Lane belongs to whoever holds the lane (io_machines.hpp).
//
// The gate word (section 5.3; proofs/genmc/stxlib_io_lanes.c names these
// bits):
//   bit 63   accepting: claims are admitted; cleared by close
//   bit 62   discard: a discard close was asked (a flush close upgraded)
//   bit 61   sends: the stream has a send direction
//   bit 59   taken: the slot holds a stream (set by adopt, cleared when
//            its debt is paid); an identity without it is stale
//   bits 16..47  the generation
//   bits 0..15   the free lanes
// One compare-exchange on it decides generation, acceptance and lanes.

#include "stxlib/casts.hpp"
#include "stxlib/detail/poison.hpp"
#include "stxlib/io.hpp"
#include "stxlib/types.hpp"

#include "core/io/io_machines.hpp"

namespace stxlib::io {

namespace detail {

inline constexpr u64 gate_accepting = static_cast<u64>(1) << 63;
inline constexpr u64 gate_discard = static_cast<u64>(1) << 62;
inline constexpr u64 gate_sends = static_cast<u64>(1) << 61;
inline constexpr u64 gate_taken = static_cast<u64>(1) << 59;
inline constexpr u32 gate_generation_shift = 16;
inline constexpr u64 gate_lane_bits = 0xffff;

// The ticket ring: a power of two at least maximum_lanes, so the at most
// sixteen outstanding tickets (each holds a lane until it is written) never
// share an entry (section 5.3, "Why the ring never collides").
inline constexpr u32 ring_size = 16;
inline constexpr u32 ring_ticket_shift = 16;
static_assert(ring_size >= maximum_lanes && (ring_size & (ring_size - 1)) == 0);

// The most segments one gathered write takes: one per lane.
inline constexpr u32 maximum_segments = maximum_lanes;

[[nodiscard]] constexpr u32 gate_generation(const u64 gate) noexcept {
    const u32 result = static_cast<u32>((gate >> gate_generation_shift) & 0xffffffffu);
    return result;
}

[[nodiscard]] constexpr u64 gate_with_generation(const u32 generation) noexcept {
    const u64 result = static_cast<u64>(generation) << gate_generation_shift;
    return result;
}

// Progress counters (section 9). The waiter adds to a plain copy and
// publishes it once per pass; any thread reads the published copy.
struct Counters final {
    u64 passes{0};
    u64 wakes{0};
    u64 events{0};
    u64 system_calls{0};
    u64 bytes_received{0};
    u64 bytes_sent{0};
    u64 messages_received{0};
    u64 messages_sent{0};
    u64 receive_pauses{0};
    u64 stale_completions{0};
    u64 protocol_violations{0};
    u64 refused_connections{0};
    u32 streams_open{0};
    u32 debts_owed{0};
};

} // namespace detail

struct alignas(64) StreamRecord final {
    // ---- shared: producers ----
    u64 gate{0};
    u64 next_ticket{1};
    u64 starved{0}; // 1 after a would_block claim; the waiter takes it when lanes free

    // ---- shared: the ticket ring (written by producers, read by the waiter) ----
    alignas(64) u64 ring[detail::ring_size]{};
    // Each entry's message length; plain, ordered by the entry's release store.
    u64 lengths[detail::ring_size]{};
    // The lanes' machines; a lane's byte belongs to whoever holds the lane.
    detail::Lane lanes[maximum_lanes]{};

    // ---- shared: consumers ----
    alignas(64) u64 retired_end{0}; // the end of the last retired grant (release)
    u32 resume_requested{0};        // 1 after Loop::resume; the waiter takes it (held streams only)

    // ---- shared: mirrors for stream_progress (relaxed) ----
    u32 states{0}; // life | receive << 8 | send << 16
    u64 bytes_received{0};
    u64 bytes_sent{0};
    u64 messages_received{0};
    u64 messages_sent{0};
    // ---- shared: a process watch (Loop::watch_process; POSIX) ----
    // A pidfd (Linux), process_watch_signal or process_watch_kqueue, or
    // process_watch_none. Taken with an exchange by whoever ends the watch.
    i64 process_handle{-1};
    i64 process_id{0}; // the watched pid (the signal fallback's look, kqueue's delete)

    // ---- waiter ----
    alignas(64) detail::StreamLife life{};
    detail::ReceiveDirection receive{};
    detail::SendDirection send{};
    HandleKind kind{HandleKind::socket};
    CloseMode close_mode{CloseMode::discard};
    bool end_known{false};  // end holds the reason the stream will end with
    bool ended_raised{false};
    bool violated{false};   // a machine answered Step::violation this pass
    bool held{false};       // a consumer answered Take::would_block: receive is full until resume
    bool skipping{false};   // Oversized::skip: the rest of an oversized line is being dropped
    bool receive_end_raised{false};
    bool process_exited{false}; // POSIX: a watched exit take_returned has not reported
    bool process_noted{false};  // POSIX: the watched exit was noted (it is raised once)
    i64 handle{-1};
    u32 generation{0};
    StreamOptions options{};
    StreamEvents events{};
    StreamEnd end{StreamEnd::closed()};

    // The receive window (section 5.2): stream byte offsets; base maps them
    // into window[0, window_bytes).
    Byte* window{nullptr};
    u64 base{0};
    u64 head{0};          // the first byte not yet consumed
    u64 delivered_end{0}; // the end of the last delivered message
    u64 scan{0};          // newline framing: the first byte not yet looked at
    u64 tail{0};          // the first byte not yet read
    usize message_limit{0};
    usize resume_room{0};

    // The send side (section 5.3).
    Byte* slab{nullptr};
    u64 send_next{1};    // the first ticket not yet wholly written
    u64 send_offset{0};  // bytes of send_next's message already written
    u64 lent_through{0}; // Windows: the ticket past the last one in the lent write
};

// A free slot's waiter fields are poisoned in AddressSanitizer builds
// (stxlib/detail/poison.hpp; sanitizer audit 2026-12-10, finding 9): from
// return_free_slot, before the free mask publishes the slot, until
// take_free_slot hands it to its next adopter. A touch of a released record
// (the serve pass after pay_debt freed it) is then a report on the thread
// that touches it, with no second thread needed. Poisoned: the machines and
// flags (life to process_noted), options, events and end, the receive
// window's offsets and the send side's progress. Left readable: the shared
// fields, which producers and stale callers read for any slot (the gate),
// `handle` and `generation`, which a backend compares against a late
// completion before it looks further, and `window` and `slab`, the slot's
// own storage that every owner of the slot keeps.
inline void poison_released_stream(const StreamRecord& record) noexcept {
    if constexpr (stxlib::detail::poisoning) {
        const uptr record_end = address_value(&record) + sizeof(StreamRecord);
        stxlib::detail::poison_region(&record.life, address_value(&record.handle) - address_value(&record.life));
        stxlib::detail::poison_region(&record.options, address_value(&record.window) - address_value(&record.options));
        stxlib::detail::poison_region(&record.base, address_value(&record.slab) - address_value(&record.base));
        stxlib::detail::poison_region(&record.send_next, record_end - address_value(&record.send_next));
    }
}

// Opens the whole record again: its slot was taken, or its loop is going.
inline void unpoison_taken_stream(const StreamRecord& record) noexcept {
    stxlib::detail::unpoison_region(&record, sizeof(StreamRecord));
}

struct ListenerRecord final {
    // ---- shared ----
    u64 gate{0}; // accepting (bit 63) | generation << 16

    // ---- waiter ----
    detail::ListenerMachine machine{};
    bool open{false}; // the slot is taken (listening, cancelling or failed)
    bool ended_raised{false};
    u32 generation{0};
    i64 handle{-1};
    ListenerOptions options{};
};

// The backend's handles. Values are host handles carried as i64.
struct Poller final {
    i64 handle{-1};     // epoll, kqueue, or the completion port
    i64 wake_read{-1};  // eventfd, or the wake pipe's read end
    i64 wake_write{-1}; // the wake pipe's write end
};

struct LoopState final {
    LoopLimits limits{};
    u32 words{0};          // mask words: ceil(streams / 64)
    u32 tokens{0};         // streams + listeners; the wake token is `tokens`
    u64 all_lanes{0};      // the gate's free mask with every lane free
    usize block_bytes{0};

    StreamRecord* streams{nullptr};
    ListenerRecord* listeners{nullptr};

    // Mask words, one bit per stream (section 8). Waiter: readable,
    // writable, paused, live (the slot is taken: open, closing or
    // debt_owed), returned. Shared (atomic): backlog, retired, closing,
    // adopted, free_slots.
    u64* readable{nullptr};
    u64* writable{nullptr};
    u64* paused{nullptr};
    u64* live{nullptr};
    u64* returned{nullptr};
    u64* backlog{nullptr};
    u64* retired{nullptr};
    u64* closing{nullptr};
    u64* adopted{nullptr};
    u64* free_slots{nullptr};

    // Listeners (at most 64): one word per fact.
    u64 listener_free{0};      // shared
    u64 listener_adopted{0};   // shared
    u64 listener_closing{0};   // shared
    u64 listener_ready{0};     // waiter: readable (POSIX) or an instance connected
    u64 listener_returned{0};  // waiter: Windows accept record came back

    Byte* backend_records{nullptr};
    Poller poller{};

    // The wake protocol (section 3.2) and the stop.
    u32 posted{1};      // shared: 1 while the waiter is awake or a wake is on its way
    u32 stopping{0};    // shared, sticky
    u32 ui_posted{0};   // shared: 1 from a post until ui_wake_taken
    u32 serving{0};     // shared: 1 while a thread serves
    u32 woken{0};       // shared: a wake() with no other fact
    u32 child_check{0}; // shared: the SIGCHLD fallback asks the waiter to look at its watched processes
    bool stop_seen{false};    // waiter: the pass has acted on stopping
    bool ui_requested{false}; // waiter
    UiWake ui{};              // set before serving
    u32 cursor{0};            // waiter: the stream after the last one served

    detail::Counters counters{};  // waiter
    detail::Counters published{}; // shared (relaxed)
    u64 send_refusals{0};         // shared (relaxed)
};

// StreamRecord::process_handle's values other than a pidfd.
inline constexpr i64 process_watch_none = -1;
inline constexpr i64 process_watch_signal = -2; // the SIGCHLD fallback looks with waitid(WNOWAIT)
inline constexpr i64 process_watch_kqueue = -3; // an EVFILT_PROC knote on process_id

// Bits of a mask word.
[[nodiscard]] constexpr u32 mask_word(const u32 slot) noexcept { return slot >> 6; }
[[nodiscard]] constexpr u64 mask_bit(const u32 slot) noexcept { return static_cast<u64>(1) << (slot & 63u); }

} // namespace stxlib::io
