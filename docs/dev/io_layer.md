# The STXlib I/O layer (normative)

This is the design as built: `include/stxlib/io.hpp`, `src/core/io.cpp`,
`src/core/io/`, and the backends `src/hosted/*/io_*.cpp`. Where it and the
code disagree, one of them is a defect. The reasons are in the surveys
(projects `desks/coordinator/roadmap/IO_LAYER_DESIGN_SURVEY_2026-11-29.md`
and its version 2); the owner's rulings, which override the surveys, are in
`desks/coordinator/DECISIONS_2026-11-29_io.md`.

## Inputs

The owner directed this layer and ruled on every choice below (2026-11-29):
readiness everywhere with the receive buffer always ours; Windows after
libuv (IOCP, zero-byte overlapped read probes, documented APIs only, named
pipes for local IPC, sockets only for TCP); a dedicated I/O thread on every
OS; no mandatory deadlines, waits that end by construction; bitmask
scheduling with a rotating cursor; atomically managed lanes for producer
writes ("how about.. atomically managed lanes?"); windows over slack with
watermarks; each stream a declared IC state machine; no futex on the
transport path; MCP round-trip latency as the headline benchmark; and
"document the state machines carefully and code tightly". The coordinator
turned the rulings into the brief this was built from; the coder chose the
shapes not named there, each marked "built choice" below.

## 1. What it is

One `Loop` owns a fixed table of streams and listeners, a poller, and every
byte buffer either uses. It moves bytes between host handles and its own
windows. It never parses, never calls application code except through the
declared events, and never waits on a peer, a producer or a consumer.

## 2. Types and ownership

| Type | Owns | Notes |
|---|---|---|
| `Loop` | the `LoopState`: one allocation made by `create`, holding the stream and listener records, every receive window, every lane slab, the mask words and the backend's per-slot records | move-only; `~Loop` requires no running serve, no outstanding `LaneClaim` and no held grant (a check that ends the process, never a use after free) |
| `LoopThread` | a `Loop` and the `Thread` that serves it | made by `start`; `stop()` moves both into a `Stopping` |
| `Stopping` | the same `Loop` and `Thread`, after the stop was delivered | `join()` joins the thread, then destroys the loop; the only path to a join |
| `StreamId`, `ListenerId` | nothing | a slot and a generation; a stale one is refused, never reused (§5.1) |
| `LaneClaim` | the claimed lanes of one message, until published | move-only; its destructor publishes what was written, or an empty message, so a ticket is never left unpublished |
| `Grant` | nothing | a message's byte range in its stream's window, for a consumer on another thread; returned with `retire` |

Handles given to `adopt` become the loop's: it closes them. Handles it makes
(`listen_local`, `connect_local`, `open_pair`) are its own from the start.

**Allocation.** `Loop::create` makes one block, sized from `LoopLimits`
with every product checked, and the backend makes its per-slot records once
in the same call. Nothing is allocated afterwards: no message, read, write,
accept or close allocates. The hardened fixed-region build therefore
allocates nothing after start-up.

## 3. Threading

- **One waiter.** One thread at a time serves a loop: `LoopThread`'s thread
  on every OS (ruling 3), so menus, drags and dialogs never wait on our
  handles. A headless program or the attach bridge may call `Loop::run` or
  `Loop::serve` on its main thread instead, or put `wait_handle()` (epoll or
  kqueue) in its own wait and call `serve(Wait::poll)`.
- **Any thread** may call `claim`, `send`, `LaneClaim::publish`, `close`,
  `retire`, `wake`, `stop`, `progress`, `stream_progress` and
  `ui_wake_taken`. None of them waits.
- **Events** run on the waiter, with no layer lock held. They may call any
  any-thread operation, including `close` of their own stream and `send`.
  They must return (no longjmp, no unwinding) and must not wait on another
  thread.
- **Nothing waits on its own waker.** The waiter never waits on a producer
  (no free lane is `would_block`), a consumer (a full window pauses reads)
  or a peer (a full kernel buffer is `blocked`). Producers and consumers
  never wait on the waiter.

### 3.1 Every wait, named (ruling 9)

| Wait | Primitive | Ended by |
|---|---|---|
| the waiter's sleep | `epoll_wait`, `kevent`, `poll`, `GetQueuedCompletionStatusEx` | `Loop::wake` (`eventfd`, `EVFILT_USER`, the wake pipe, `PostQueuedCompletionStatus`) or a handle event |
| `Stopping::join` | `Thread::join` | the stop, delivered before `Stopping` exists; `run` then returns once every slot is closed and every kernel record returned (§6) |

There is no other wait, no futex and no spin on the transport path.
Coordination is atomic ownership (the gate word, the ticket ring) and mask
words. A producer that wants to wait for room, or a consumer for a message,
does so in its own code, outside the layer.

### 3.2 The wake protocol

`posted` is one word in the loop. Any thread that leaves work (a publish, a
retire, a close, a stop) stores its fact first (a mask bit, with a
sequentially consistent read-modify-write), then does
`if (posted.exchange(1) == 0) backend wake`. The waiter, before it sleeps,
stores `posted = 0` (sequentially consistent) and re-reads every atomic
mask; if any is non-zero it stores `posted = 1` and does not sleep. After
its sleep it stores `posted = 1`. So while the waiter is awake no wake
system call is made (an event that publishes a reply costs none), and a
fact stored while it decides to sleep is either seen by the re-read or
followed by a wake. GenMC checks it (`proofs/genmc/stxlib_io_cancel.c`,
scenario 1).

### 3.3 The UI hook (GUI.Forms' part comes later)

`Loop::set_ui_wake(UiWake{context, post})`, called before serving. An event
that wants the UI thread to look calls `loop.request_ui_wake()`; at the end
of the pass the waiter calls `post(context)` once, and only if `ui_posted`
went from 0 to 1. The UI thread calls `ui_wake_taken()` (stores 0) before it
drains its own mailbox, so a request made during the drain posts again.
`post` must not block and must not call into the loop except the any-thread
operations. GUI.Forms provides `post` per host:

| Host | `post` |
|---|---|
| Windows | `PostMessageW` to the dispatcher window (pumped by modal loops) |
| Linux X11, Wayland; FreeBSD | the existing `WakeChannel::wake` in the UI's poll set |
| macOS | a version-0 `CFRunLoopSource` in common modes: `CFRunLoopSourceSignal`, then `CFRunLoopWakeUp` |
| headless, the bridge | none: events already run on the main thread |

## 4. Backends

Chosen when STXlib is built: Linux epoll; macOS and FreeBSD kqueue; `poll`
where `STXLIB_IO_POLL` is set (any POSIX host; CI builds it on Linux and
macOS so the fallback stays tested); Windows IOCP; Emscripten `unsupported`
(its completion-shaped edges come later and fit as producers, §7).

| | epoll | kqueue | poll | IOCP |
|---|---|---|---|---|
| Registration | once per handle: `EPOLLIN \| EPOLLOUT \| EPOLLRDHUP \| EPOLLET`, `data.u32` = token | `EVFILT_READ` and `EVFILT_WRITE`, `EV_CLEAR`, `udata` = token | the `pollfd` array rebuilt per wait from the mask words: `POLLIN` while receive is armed, `POLLOUT` while send is blocked | the handle associated with the port, key = token; `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` |
| Wake | `eventfd` (non-blocking), level | `EVFILT_USER` ident 0, `NOTE_TRIGGER` | a non-blocking pipe | `PostQueuedCompletionStatus`, key = wake token |
| Readable | edge sets the bit; read until `EAGAIN` | the same | level; read until `EAGAIN` | see below |
| Writable | edge sets the bit | the same | level | see below |
| Close | `close` (deregisters) | `close` | `close` | `CancelIoEx` on each lent record, `CloseHandle`; the slot waits in `debt_owed` for the packets |

A token is a slot index; listeners follow the streams; one token is the
wake. A harvest takes at most 64 events and only ORs bits.

**Windows (ruling 2: libuv's shape, documented APIs only, no AFD).**
- *Named pipes* (local IPC; `listen_local`, `connect_local`, `open_pair`):
  byte mode, overlapped, `PIPE_REJECT_REMOTE_CLIENTS`. Receive: in `ready`,
  `PeekNamedPipe` gives the bytes available; an overlapped `ReadFile` of at
  most that many into the window's tail completes at once (no packet, by
  the skip mode). With nothing available, a zero-byte overlapped `ReadFile`
  is the probe: it lends the receive record and no buffer, and its packet
  means "data or the end". A Peek-sized read that pends anyway is
  `read_lent`, declared. Send: an overlapped `WriteFile` of the head lane's
  remaining bytes, one at a time (a pipe write takes one buffer); immediate
  success continues with the next lane, a pend lends that range
  (`write_lent`) until its packet.
- *TCP sockets* (`adopt` of a connected `SOCKET` made with
  `WSA_FLAG_OVERLAPPED`; set non-blocking with `FIONBIO`): receive with
  `recv` until `WSAEWOULDBLOCK`, then a zero-byte overlapped `WSARecv` as
  the probe; send with a gathered non-blocking `WSASend`, and on
  `WSAEWOULDBLOCK` an overlapped `WSASend` of the remainder (`write_lent`).
- *Listener*: a named-pipe instance with an overlapped `ConnectNamedPipe`
  (the accept record lent); on its packet, or `ERROR_PIPE_CONNECTED`, the
  instance becomes a stream and a fresh instance is armed.
- A packet's result is read with `GetOverlappedResult(..., FALSE)`, which
  does not wait. A packet whose record's generation is not the slot's is
  stale: counted, never applied.
- TCP listening on Windows needs `AcceptEx`, which the documented headers
  reach only through a runtime pointer; it is left out (§11).

**POSIX.** Every handle is non-blocking and close-on-exec. `Loop::create`
calls `ignore_broken_pipes` (events.hpp), so a write to a closed peer is
`EPIPE`, never a signal. `listen_local` and `connect_local` are AF_UNIX
stream sockets; `open_pair` is `socketpair`. TCP sockets are adopted.

## 5. Streams

### 5.1 Identity

A stream is a slot index and a 32-bit generation. The generation advances
when a slot's debt is paid; a slot whose generation would pass `u32_max` is
`retired` and never used again (house style §3: an identity is never
reused). Every any-thread call checks the generation in the slot's gate
word (§5.4) in the same atomic step that acts on it.

### 5.2 Receive: a window over slack

Two integers and a buffer. `tail` is the waiter's (it reads into
`[tail, end)`); `head` is the consumer's. Offsets are 64-bit stream byte
counts; `base` maps them into the buffer. The framer keeps `scan`, the first
byte it has not looked at, so each byte is looked at once.

- **Framing** is fixed per stream (`StreamOptions::framing`) and is one
  function per kind, chosen when the stream is made: `newline` (`memchr`
  over new bytes; the message excludes `\n` and a trailing `\r`), `bytes`
  (each read's new bytes), `length_prefixed` (a 4-byte little-endian length,
  then the payload; the length is checked against `message_limit` before the
  body is waited for). A message longer than `message_limit` ends the
  stream with `StreamEnd::oversized`; nothing grows.
- **Delivery** is fixed per stream (`StreamOptions::delivery`):
  - `inline`: `message` gets a view valid until it returns; `head` moves at
    once.
  - `granted`: `message` gets a `Grant`; the consumer, on any thread, reads
    `Loop::granted(grant)` and calls `retire(grant)` exactly once per grant,
    in delivery order. `retire` stores the grant's end in the stream's
    `retired` word (release) and sets the stream's bit in the `retired`
    mask; the waiter moves `head` from it.
- **Compaction** (copying `[head, tail)` to the start) happens only when no
  grant is live, so a consumer's view never moves. The window's slack
  exceeds `message_limit` (principle 3), so a message is always contiguous.
- **Backpressure.** When `[tail, end)` is empty and compaction cannot make
  room, receive moves to `full` (the `paused` bit): no read is issued, the
  kernel buffer fills and the peer's writes slow. Reads resume when retires
  free `resume_room_bytes` (default a quarter of the window). No writer
  anywhere blocks on a peer.
- **Budget.** A pass reads at most one window per stream; a stream cut
  short keeps its `readable` bit and the next wait polls.

### 5.3 Send: lanes (ruling 6)

Each stream has `lanes` lanes (1 to 16, fixed at `create`), each
`lane_bytes` long, in one slab.

- **The gate word** (64 bits, one per stream): bit 63 *accepting*, bits
  16..47 the generation, bits 0..15 the free lanes.
- **Claim** (`Loop::claim(stream, bytes)`, any thread): `k` lanes for
  `bytes` (`ceil(bytes / lane_bytes)`, at least 1). Load the gate; refuse
  `refused_stale` on a generation mismatch, `refused_closed` without
  *accepting*, `refused_oversized` when `k > lanes`, `would_block` when
  fewer than `k` lanes are free (and mark the stream *starved*). Otherwise
  pick the `k` lowest free bits (`x & -x`, `k` times) and compare-exchange
  the gate from what was loaded to it without them; on failure, decide again
  from the value returned. One compare-exchange decides generation,
  acceptance and the lanes at once, so a claim can never land in a closed
  or reused stream. Then one `fetch_add` on the stream's ticket counter
  gives the order ticket (tickets start at 1 and never wrap: 48 bits).
- **Encode in place.** The producer writes into `LaneClaim::segment(i)`
  (the claimed lanes in ascending index; a message longer than a lane
  continues in the next segment). It never waits between claiming and
  publishing.
- **Publish** (`LaneClaim::publish(written)`): lanes past `written` go back
  to the gate at once (`fetch_or`, release); the message's length goes into
  the ticket ring's length slot; then the ring entry
  `ring[t & 15] = (t << 16) | used_mask` is stored with release; then the
  stream's bit in the `backlog` mask, and the wake (§3.2). Publishing zero
  bytes is legal and publishes an empty ticket, which is how an abandoned
  claim keeps the order.
- **Gather** (waiter): from `send_next`, load `ring[t & 15]` with acquire;
  while its ticket is `t`, append its lanes to the gather list (at most 16
  segments) and move to `t + 1`. Then one `writev` (POSIX), one `WSASend`
  (Windows sockets) or `WriteFile`s lane by lane (Windows pipes).
- **Retire** (waiter): walk the bytes written; each fully written message's
  lanes are freed, `send_next` moves past it; a partly written one keeps
  `send_offset`. Then one `fetch_or` returns the freed lanes to the gate
  (release). If the stream was *starved*, `writable` is raised: a lane
  freeing is a wake.
- **Why the ring never collides.** A ticket holds at least one lane until it
  is retired, so at most 16 tickets are outstanding and `t & 15` names one
  outstanding ticket. Ring entries carry the ticket, so an old entry never
  matches.
- **Order.** Strict ticket order. A ticket claimed but not yet published
  holds back later ones; that head-of-line delay is bounded by its
  producer's encode time, never by the peer.

### 5.4 Close, cancel and debt

`close(stream, CloseMode)` from any thread: one compare-exchange clears
*accepting* (if the generation matches; a stale identity is refused, a
second close is `already_closing`), then the stream's bit in the `closing`
mask and the wake. The request is sticky and reaches the waiter without
queuing behind any operation: it is a mask bit, read at every harvest.

The waiter then:
1. `flush` mode: stops reading and keeps writing published tickets while the
   peer takes them; when send is `idle`, `ended` or `failed` (or a later
   `discard` close arrives), goes on. `discard`: goes on at once.
2. Closes both directions. A direction holding a lent Windows record moves
   to `cancelling` and `CancelIoEx` is issued for it.
3. Discards every published ticket, closes the handle (POSIX: deregistered
   by the close), raises `ended` once, and moves the lifecycle to
   `debt_owed`.
4. Leaves `debt_owed` when every debt is paid: every lane free in the gate
   (producers still encoding publish into the closed stream and their
   tickets are discarded), every grant retired, and no record lent to the
   kernel (Windows: at most one receive record and one send record, each
   returned by exactly one packet, which IOCP always delivers for an
   operation that started). Then the generation advances (or the slot is
   `retired`) and the slot is free. No timer is involved.

Peer end: when receive ends and `StreamOptions::close_on_peer_end` is set
(the default), the waiter closes the stream in `flush` mode itself. A send
that finds the peer gone (`EPIPE`, `ERROR_NO_DATA`, `ERROR_BROKEN_PIPE`)
ends send and closes the stream in `discard` mode.

`StreamEnd` says why, once: `peer_closed`, `closed` (ours), `stopped`,
`oversized`, `protocol_violation`, or `failed` with the host's code.

## 6. Listeners and the loop's own lifecycle

- `listen_local(path, options)` makes a listener (AF_UNIX on POSIX; a
  named-pipe server on Windows, path `\\.\pipe\<name>`). Each accepted
  connection becomes a stream with the listener's stream options and
  events, then `accepted` is raised. With no free stream slot the
  connection is refused (closed at once) and counted; the listener keeps
  listening.
- `Loop::stop()` (any thread) sets the sticky stop bit and wakes. `run`
  then closes every stream (`discard`, `StreamEnd::stopped`) and listener
  and returns when no slot is open or closing and no record is lent to the
  kernel. Lanes still claimed and grants still held do not hold `run`
  back: they are borrows of the loop, which its owner ends before the
  join (`~Loop` checks it).

## 7. The fusion (ruling 7)

Every direction is a window over slack with one producer end and one
consumer end; the core sees only "an end moved" and "a mark was crossed".
Readiness backends move the receive tail on readiness and the send head on
`writev`. Completion-shaped edges only move the same ends: the Windows pipe
write's packet moves the send head; a later Emscripten WebSocket callback
will copy into the receive tail; a later file-read pool task will be lent
`[tail, tail + n)` and move the tail on completion. None needs a second
core.

## 8. The scheduler (ruling 5)

The stream table is fixed at `create`; a stream is a bit. Per 64 streams
one word per fact:

| Mask | Written by | Meaning |
|---|---|---|
| `readable`, `writable` | the harvest (waiter only) | an edge or a packet |
| `paused` | the waiter | receive is `full` |
| `live` | the waiter | the slot is `open` or `closing` |
| `backlog` | producers (atomic `fetch_or`), taken by `exchange` at harvest | published tickets |
| `retired` | consumers (atomic), taken at harvest | grants returned |
| `closing` | `close` (atomic), taken at harvest | a close to act on |
| `returned` | the Windows harvest | a lent record came back |

The pass computes, a word at a time:
`read_now = readable & ~paused & live`,
`write_now = (writable | backlog_taken) & live`,
`run = read_now | write_now | retired_taken | closing_taken | returned | debt`,
then walks `run` with `ctz` and `x &= x - 1`, starting at the rotating
cursor (the stream after the last one served last pass), so no stream is
always first. The per-stream task decides on states, never per byte. The
state between passes is the mask words and the cursor.

## 9. Progress counters (ruling 4)

`Loop::progress()` returns `LoopProgress` (relaxed loads of counters the
waiter adds once per pass): `passes`, `wakes` (returns from the backend
wait), `events` (harvested), `system_calls` (reads, writes, probes,
accepts the loop issued), `bytes_received`, `bytes_sent`,
`messages_received`, `messages_sent`, `send_refusals` (`would_block`
claims), `receive_pauses`, `stale_completions`, `protocol_violations`,
`refused_connections`, and the gauges `streams_open` and `debts_owed`.
`stream_progress(id)` gives one stream's bytes, messages and states. Hang
detection lives outside the layer and judges progress from these; the layer
never kills anything.

## 10. Results

Every call says accepted, refused (why) or ended (why); nothing is partial.
`SendResult`: `accepted`, `would_block`, `refused_closed`, `refused_stale`,
`refused_oversized`. `CloseResult`: `accepted`, `already_closing`,
`refused_stale`. Creation and handle calls return `OperationResult` with
an `ErrorRecord` (kind and host code).

## 11. Deliberately left out

- **io_uring** (owner: complexity and its security history) and **AFD poll**
  on Windows (undocumented; ruling 2).
- **Mandatory deadlines** and fail-fast timers (ruling 4). A per-operation
  deadline is optional policy; the API has room for it in `StreamOptions`
  but this version builds none, since no caller needs one yet.
- **Bulk transfer over MCP** (ruling 10): no file transfer, side streams or
  `sendfile`. The windows and lanes keep the high-bandwidth capability.
- **TCP listening on Windows** (`AcceptEx`, see §4) and TCP `connect`
  everywhere: TCP streams are adopted. AF_UNIX on Windows (named pipes
  replace it, ruling 2).
- **The blocking adaptor** for inherited synchronous handles (Windows stdin)
  and file reads on a pool: they are edges (§7) and arrive with the
  migration that needs them (MCP stdio).
- **Callers.** No MCP, attach, door or hosted code moves in this version;
  migration follows v1 §11's order.
- **A two-level mask** for tables of thousands of streams; `maximum_streams`
  is 4096 and a pass costs one word per 64 slots.

## 12. The state machines

Section 13 lists every state, event, transition and refusal. The
declarations are `src/core/io/*.ic.toml` and `include/stxlib/io_*.ic.toml`;
the GenMC models are `proofs/genmc/stxlib_io_lanes.c` and
`proofs/genmc/stxlib_io_cancel.c`.

## 13. State tables

(Added with the declarations.)
