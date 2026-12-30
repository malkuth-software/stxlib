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

The migration (2026-11-29) added what its callers need, under the same
rulings and the owner's later ones (named pipes, never AF_UNIX, on
Windows; the attach endpoint's per-user security kept): consumer
pushback (`Take`, `resume`), `Oversized::skip`, `receive_ended`, the
user's-own checks on both ends of a local endpoint, and the blocking edge
(§15). The coordinator's brief named the callers and the order; the shapes
are the coder's.

## 1. What it is

One `Loop` owns a fixed table of streams and listeners, a poller, and every
byte buffer either uses. It moves bytes between host handles and its own
windows. It never parses, never calls application code except through the
declared events, and never waits on a peer, a producer or a consumer.

## 2. Types and ownership

| Type | Owns | Notes |
|---|---|---|
| `Loop` | the `LoopState`: one allocation made by `create`, holding the stream and listener records, every receive window, every lane slab, the mask words and the backend's per-slot records | move-only; `~Loop` requires no running serve, no outstanding `LaneClaim` and no held grant (a check that ends the process, never a use after free); a loop destroyed with streams still open runs the stop itself first (built choice), so its `ended` events run inside the destructor: every events context must outlive the loop (declared before it). No event runs after `serve`, `run`, `~Loop` or `Stopping::join` has returned; `close` and `stop` only ask, and their `ended` events follow on the waiter |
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
  `retire`, `wake`, `stop`, `progress`, `stream_progress`,
  `ui_wake_taken`, and the handle calls `adopt`, `open_pair`,
  `connect_local`, `listen_local` and `close_listener`. None of them waits.
  A handle call takes a free slot with one compare-exchange on the
  free-slot mask, fills the record, publishes it with a release store of
  the gate and the slot's bit in the `adopted` mask, and wakes; the waiter
  takes the slot at its next harvest (built choice: GUI.Forms adopts from
  its own thread while `LoopThread` serves).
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
followed by a wake. `Loop::wake`, which brings no other fact, stores the
`woken` word first, and the re-read includes it; so does a stop the waiter
has not yet acted on. GenMC checks it (`proofs/genmc/stxlib_io_cancel.c`,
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
where `STXLIB_IO_POLL` is set (any POSIX host; CI is to build it on Linux and
macOS so the fallback stays tested, an integrator step not yet in `ci.yml`); Windows IOCP; Emscripten `unsupported`
(below).

**Emscripten: no backend (owner ruling, web I/O study, 2026-12-06).**
`Loop::create` answers `unsupported` there, on purpose. Nothing on the web
needs the loop:
- GUI.Forms' browser host takes its input from the page's events, posted to
  its own queue;
- its files are the program's in-memory file system, filled and drained by
  the page (choosers, drops, saves);
- its waits are futex waits on the program's worker.
A page offers sockets, pipes and child processes only as completion-shaped
browser APIs (WebSocket, WebTransport, fetch streams), so a backend comes
only when a streaming web feature is proposed. Its callbacks would then
fit the core as producers (§7), and no waiter would run on the browser's
main thread (GUI.Forms' web host README).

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
  (`write_lent`) until its packet. A Windows write never comes back short:
  IOCP has no writable edge, so what is not taken at once is lent.
- *TCP sockets* (`adopt` of a connected `SOCKET` made with
  `WSA_FLAG_OVERLAPPED`; set non-blocking with `FIONBIO`): receive with
  `recv` until `WSAEWOULDBLOCK`, then a zero-byte overlapped `WSARecv` as
  the probe; send with a gathered non-blocking `WSASend`, and on
  `WSAEWOULDBLOCK` an overlapped `WSASend` of the remainder (`write_lent`).
- *Listener*: a named-pipe instance with an overlapped `ConnectNamedPipe`
  (the accept record lent); on its packet, or `ERROR_PIPE_CONNECTED`, the
  instance becomes a stream and a fresh instance is armed. A handle is
  associated with one port once for its life, so every handle's completion
  key is 0 and a packet is told apart by its `OVERLAPPED`, the first member
  of the record that issued it; the instance keeps its association when it
  becomes a stream.
- *`open_pair`*: a server instance named from the process id, the loop's
  address and a counter, made with `FILE_FLAG_FIRST_PIPE_INSTANCE` and one
  instance, then the client end; the pair is refused unless
  `GetNamedPipeClientProcessId` is this process.
- A packet's result is read with `GetOverlappedResult(..., FALSE)`, which
  does not wait. A packet whose record's generation is not the slot's is
  stale: counted, never applied.
- TCP listening on Windows needs `AcceptEx`, which the documented headers
  reach only through a runtime pointer; it is left out (§11).
- *Process exits* (`Loop::watch_job`, migration 2026-11-29): a job object
  is associated with the port (`JobObjectAssociateCompletionPortInformation`)
  under a key holding the stream's slot plus one and its generation, never
  0, so the harvest tells a job's packet from the I/O packets and the wake
  by its key before it reads the `OVERLAPPED` (which for a job message is a
  process ID). `JOB_OBJECT_MSG_EXIT_PROCESS` and
  `JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS` mark the slot returned with
  `job_exited`, and the stream's `process_exited` event follows in that
  pass; other job messages are dropped, and a key whose generation is not
  the slot's is stale. A waiter so learns of a child's exit without
  looking. The host does not promise delivery of job messages, so a
  consumer takes the event as a prompt to look at its process and still
  learns of the end from the stream or its own bound. Associate the job
  while a process of it runs (start it suspended, resume it after
  `watch_job`): an empty job sends nothing. Other hosts answer
  `unsupported`; POSIX hosts watch a process by its ID instead
  (`watch_process`, below).
- *Process exits on POSIX* (`Loop::watch_process(stream, pid)`, migration
  2026-11-29, replacing a 2 ms `waitpid(WNOHANG)` poll in GUI.Forms'
  `ChildProcess::wait_for`): the exit of one child of this process becomes
  the stream's `process_exited`, once, as `watch_job` does on Windows.
  The watch never reaps: the caller reaps with one `waitpid` after the
  event, so the status stays the caller's. One process per stream
  (`limit_exceeded`, `busy`); the watch ends when the stream closes.
  One watch per child in a loop, on every POSIX backend: a second stream
  asking to watch a process another stream of the loop already watches is
  refused (`invalid_argument`, `busy`). kqueue keys its process knote by
  the pid alone, so a second watch would take the first's key and its
  delete would remove the first's knote; the rule is the same everywhere,
  so a program sees one behaviour on every POSIX host.
  - Linux: `pidfd_open` (raw syscall, kernel 5.3), registered with epoll
    or poll under a key holding slot, generation and kind; readable means
    exited. Without it (`ENOSYS`), epoll falls back to a `SIGCHLD`
    self-pipe: the loop installs a handler only while `SIGCHLD` is at its
    default (never chaining a program's own handler; otherwise
    `unsupported`). The handler writes a byte (errno saved); the harvest
    drains the pipe and checks each watched pid with
    `waitid(P_PID, WEXITED | WNOHANG | WNOWAIT)`, which leaves the zombie
    for the caller's reap.
  - macOS and FreeBSD: kqueue `EVFILT_PROC` with `NOTE_EXIT` (one-shot).
    A process that is already gone (`ESRCH`, including a zombie on some
    kernels) is refused as `invalid_state`: the caller reaps at once.
  - The poll backend without a pidfd (macOS's poll fallback) and the
    Windows and Emscripten hosts answer `unsupported`; the caller then
    learns of the exit through its stream's end or its own bound.
  - Residual races (without a build to test them): a `watch_process` that
    races the stream's close from another thread may leave the pidfd to
    the close's take-back; the poll backend may read a pidfd being closed
    by take-back, which it treats as stale.

**POSIX.** Every handle is non-blocking and close-on-exec. `Loop::create`
calls `ignore_broken_pipes` (events.hpp), so a write to a closed peer is
`EPIPE`, never a signal. A guest module (`STXLIB_STATE_PRIVATE`) leaves the
host program's dispositions alone: each write holds SIGPIPE on its thread
and takes back the one it raised (`hosted/posix/broken_pipe.hpp`). `listen_local` and `connect_local` are AF_UNIX
stream sockets; `open_pair` is `socketpair`. TCP sockets are adopted. A
listener removes the socket path it made when it closes; an existing path
is refused (`limit_exceeded`, `HostCode::busy`), never removed. An accept
that finds the process out of descriptors leaves the connection queued and
keeps listening. epoll removes a handle's registration before it is closed
(a duplicate held elsewhere would keep it alive).

**The user's own (migration, 2026-11-29).** A local endpoint is this user's
only, on every host, and both ends check:
- *Listening.* POSIX: the socket path is `chmod 0600` between `bind` and
  `listen` (fchmod does nothing on a Linux socket), so no connection is
  taken before the mode holds. Windows: every pipe instance carries a
  protected DACL with one entry, `GENERIC_ALL` for the process token's user
  SID, built into the loop's record at `create` (no allocation), and
  `PIPE_REJECT_REMOTE_CLIENTS`.
- *Accepting.* Before an accepted handle becomes a stream, the peer's user
  is read: `SO_PEERCRED` (Linux, with the pid), `getpeereid` (macOS and
  FreeBSD; macOS gives the pid with `LOCAL_PEERPID`, FreeBSD with
  `LOCAL_PEERCRED`'s `cr_pid`), or on Windows
  `GetNamedPipeClientProcessId`, then that process's token user, compared
  with `EqualSid`, and its mandatory integrity level. The peer must match
  in user and privilege: on POSIX the effective uid and gid, on Windows the
  token user and integrity level, so an unelevated process of this user
  never reaches an elevated one, nor the reverse. Another user's
  connection (`other_user`), this user's at another privilege
  (`other_privilege`), or one whose user the host will not say
  (`unknown_user`), is closed unread, counted in `refused_connections`, and
  `ListenerEvents::refused` says why. `accepted` carries the peer's process
  id (0 where the host does not say).
- *Connecting.* `connect_local` reads the server's user the same way
  (`getpeereid`/`SO_PEERCRED`; `GetNamedPipeServerProcessId` on Windows) and
  refuses an endpoint of another user or privilege with `permission_denied`,
  the handle closed
  unwritten. A name squatted by another user can deny service; it never
  reads or writes as us. A POSIX connect that answers `EINPROGRESS` cannot
  be checked yet and fails as busy (AF_UNIX connects complete at once on
  the hosts we build).
- Windows pipe names are taken with or without the `\\.\pipe\` prefix.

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
  stream with `StreamEnd::oversized`; nothing grows. With
  `Oversized::skip` (newline framing, in-place delivery only) an over-long
  line is dropped instead: one `Message` with `oversized` set and no bytes
  says so as soon as the line is known too long, the rest of the line is
  dropped as it arrives (`skipping`, head moving with it), and the stream
  goes on after its newline. MCP answers such a line with -32600 and keeps
  serving.
- **Delivery** is fixed per stream (`StreamOptions::delivery`):
  - `in_place`: `message` gets a view valid until it returns; `head` moves
    at once.
  - `granted`: `message` gets the view and its `Grant`; the consumer, on
    any thread, reads the view until it calls `retire(grant)`, exactly once
    per grant, in delivery order. A granted stream with no `message` event
    consumes each message at once. `retire` stores the grant's end in the stream's
    `retired` word (release) and sets the stream's bit in the `retired`
    mask; the waiter moves `head` from it.
- **Compaction** (copying `[head, tail)` to the start) happens only when no
  grant is live, so a consumer's view never moves. The window's slack
  exceeds `message_limit` (principle 3), so a message is always contiguous.
- **Backpressure.** When `[tail, end)` is empty and compaction cannot make
  room, receive moves to `full` (the `paused` bit): no read is issued, the
  kernel buffer fills and the peer's writes slow. Reads resume once every
  grant is retired, when compaction can make room (nothing frees more
  after that). No writer
  anywhere blocks on a peer.
- **Budget.** A pass reads at most one window per stream; a stream cut
  short keeps its `readable` bit and the next wait polls.
- **Pushback (migration, 2026-11-29).** `message` returns `Take`. A consumer
  that cannot take a message now (its queue is full, its worker has not
  decided yet) answers `Take::would_block`: nothing moves (`delivered_end`
  stays, no grant exists), receive moves to `full` with the stream's `held`
  flag and `paused` bit, and no read is issued, so the kernel buffer fills
  and the peer slows, as with a full window. `Loop::resume(stream)` (any
  thread) stores `resume_requested` and sets the stream's `retired` mask bit
  (the waiter reads the request where it reads retires); the waiter then
  clears `held`, notes `room_returned` and frames again from the refused
  message, which is delivered first. The request is sticky, so a resume
  that races ahead of its refusal is not lost: the consumer is asked again
  at once. A held stream never resumes on window room alone. Closing a held
  stream ends it as usual.
- **Receive end without close.** With `close_on_peer_end` false, the peer's
  end raises `receive_ended` once; the stream stays open for sending until
  it is closed (MCP answers what is in flight, then closes).

### 5.3 Send: lanes (ruling 6)

Each stream has `lanes` lanes (1 to 16, fixed at `create`), each
`lane_bytes` long, in one slab.

- **The gate word** (64 bits, one per stream): bit 63 *accepting*, bit 62
  *discard* (a discard close was asked), bit 61 *sends* (the stream has a
  send direction), bit 59 *taken* (the slot holds a stream: set by adopt,
  cleared when the debt is paid, so an identity of a free slot is stale),
  bits 16..47 the generation, bits 0..15 the free lanes.
- **Claim** (`Loop::claim(stream, bytes)`, any thread): `k` lanes for
  `bytes` (`ceil(bytes / lane_bytes)`, at least 1). Load the gate; refuse
  `refused_stale` on a generation mismatch, `refused_closed` without
  *accepting*, `refused_oversized` when `k > lanes`, `would_block` when
  fewer than `k` lanes are free. Before it answers `would_block` the claim
  marks the stream *starved* (sequentially consistent) and loads the gate
  again: either that load sees lanes the waiter freed, or the waiter's
  exchange of *starved* after its `fetch_or` sees the mark and raises
  `writable`. A refusal never loses its wake. Otherwise
  pick the `k` lowest free bits (`x & -x`, `k` times) and compare-exchange
  the gate from what was loaded to it without them; on failure, decide again
  from the value returned. One compare-exchange decides generation,
  acceptance and the lanes at once, so a claim can never land in a closed
  or reused stream. Then one `fetch_add` (acq_rel) on the stream's ticket
  counter gives the order ticket (tickets start at 1 and never wrap: 48
  bits). Its order keeps a ring slot's laps in order: ticket `t + 16` is
  stored into `t`'s slot only after `t`'s own store, since some ticket in
  between claimed a lane that gathering `t` freed (16 lanes at most), and
  every later `fetch_add` happens after that one. A relaxed counter would
  let `t`'s store land last and erase `t + 16` (GenMC found it).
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
  claim keeps the order; an empty ticket keeps its lowest lane until the
  waiter walks it, so every outstanding ticket holds a lane (below).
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
  named-pipe server on Windows, path `\\.\pipe\<name>`), this user's only
  (§4, "The user's own"). Each accepted connection of this user becomes a
  stream with the listener's stream options and events, then `accepted` is
  raised with the peer's process id. Another user's connection, or one
  arriving with no free stream slot, is refused (closed at once), counted,
  and `refused` says why; the listener keeps listening.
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
| `readable`, `writable` | the harvest (waiter only) | an edge or a packet; the waiter also keeps a bit set for a stream it cut short. The stream's task reads and clears `readable` after it has taken the packets and the retires (which set it as they move receive to `ready`), just before it reads, so on Windows the bit is set only while receive is `ready`, never while a record is lent |
| `paused` | the waiter | receive is `full` |
| `live` | the waiter | the slot is taken: `open`, `closing` or `debt_owed` |
| `adopted` | handle calls (atomic), taken at harvest | a slot to make live |
| `backlog` | producers (atomic `fetch_or`), taken by `exchange` at harvest | published tickets |
| `retired` | consumers (atomic), taken at harvest | grants returned |
| `closing` | `close` (atomic), taken at harvest | a close to act on |
| `returned` | the Windows harvest | a lent record came back |

The pass computes, a word at a time:
`read_now = readable & ~paused & live`,
`write_now = (writable | backlog_taken) & live`,
`run = (read_now | write_now | retired_taken | closing_taken | returned) & live`,
then walks `run` with `ctz` and `x &= x - 1`, starting at the rotating
cursor (the stream after the last one served last pass), so no stream is
always first. The per-stream task decides on states, never per byte. The
state between passes is the mask words and the cursor.

The shared bits only make a stream run: what they announce is read from
the ring, the `retired` word and the gate, so a bit taken before its slot
was live loses nothing. A debt is checked whenever its stream runs; each
payment (a publish, a retire, a packet) brings a bit that runs it.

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
- **File reads on a pool**: an edge (§7) for the caller that needs one. The
  blocking edge for inherited synchronous handles is §15.
- **Callers** move in the migration (v1 §11's order): the attach bridge,
  MCP, attach and the door, hosted content, child stdio and the console.
- **A two-level mask** for tables of thousands of streams; `maximum_streams`
  is 4096 and a pass costs one word per 64 slots.

## 12. The state machines

Section 13 lists every state, event, transition and refusal. The
declarations are `src/core/io/*.ic.toml` and `include/stxlib/io_*.ic.toml`;
the GenMC models are `proofs/genmc/stxlib_io_lanes.c` and
`proofs/genmc/stxlib_io_cancel.c`.

## 13. State tables

Every machine is total: each cell of each table below is defined.

- **bold** state: the event moves the machine there (`Step::moved`).
- `i`: ignored, with nothing changed, for the reason the event's row gives
  (a fact that means nothing in that state, or a sticky request already
  acted on) (`Step::ignored`).
- `O`: owed. A lent Windows record must come back first; the caller issues
  `cancel_lent` and the record's packet later brings `lent_returned`
  (`Step::owed`).
- `V`: violation. The pair cannot happen in a correct loop; it goes to the
  one fallback: the stream fails with `StreamEnd::protocol_violation`, the
  loop counts it in `protocol_violations`, and the close follows
  (`Step::violation`).

Stale completions never reach a machine: a packet whose record's
generation is not the slot's is refused and counted before (§4). A stale
`StreamId` never reaches one either: every any-thread call checks the
generation in the gate word (§5.1).

The declarations are `src/core/io/stream_life.ic.toml`,
`stream_receive.ic.toml`, `stream_send.ic.toml`, `lane.ic.toml` and
`listener.ic.toml` (the machines in `src/core/io/io_machines.hpp`), and
`include/stxlib/io_loop.ic.toml`, `io_loop_thread.ic.toml` and
`io_stopping.ic.toml` for the public types. `tests/io_machines_tests.cpp`
drives every cell of the five tables; `tools/ic_deduce.py` reads every
transition and refusal of them from the code (all discharged).

### The stream as a product

A stream is one record holding `StreamLife`, `ReceiveDirection` and
`SendDirection` (states 5 x 9 x 8). The generator has no product states,
so they are three declarations; the product's invariants are kept by
`src/core/io.cpp` and checked by `check_stream` after each stream's task
(a requirement, never compiled out: `require.hpp`):

| Life | Receive | Send |
|---|---|---|
| `free`, `retired` | `closed` | `closed` |
| `open` | anything but `cancelling` | anything but `cancelling` |
| `closing` | `closed` or `cancelling` (both modes stop reading when the close is acted on) | any but `cancelling` |
| `debt_owed` | `closed` or `cancelling` | `closed` or `cancelling` |

The product's own transitions, all made by the waiter in `serve_stream`:

| Product event | Steps |
|---|---|
| adopt | life `adopt`; receive `start` unless send-only; send `start` unless receive-only |
| close acted on | life `request_close`; receive `close` (if owed: `cancel_lent` and `CancelIoEx`); in discard mode, or once send is `idle`, `ended` or `failed`: send `close` (if owed: `cancel_lent`), published tickets discarded (lanes `discard`), handle closed, `ended` raised, life `closed` |
| debt paid | gate's free mask full, `retired` word equal to the delivered end, no record lent: life `debt_paid` (or `exhausted` at `u32_max`), the generation advances in the gate, the slot's bit returns to the free-slot mask |
| receive ended | with `close_on_peer_end`: close acted on, flush mode |
| send ended or failed | close acted on, discard mode |
| violation | `protocol_violations` counted; close acted on, discard mode, `StreamEnd::protocol_violation` |

### Stream lifecycle (`StreamLife`, 5 states, 5 events)

| State | Meaning |
|---|---|
| `free` | unused; generation g |
| `open` | adopted; both directions live |
| `closing` | close asked; flushing (flush mode) |
| `debt_owed` | handle closed; claimed lanes, held grants or lent records still out |
| `retired` | generation exhausted; never reused |

| Event (cause) | `free` | `open` | `closing` | `debt_owed` | `retired` |
|---|---|---|---|---|---|
| `adopt` (a slot was taken for a handle) | **open** | V | V | V | V |
| `request_close` (close, peer end with close_on_peer_end, a failure, or stop) | i | **closing** | i | i | i |
| `closed` (flushed or discarded; directions closed or cancelling; handle closed) | V | V | **debt_owed** | V | V |
| `debt_paid` (every lane free, every grant retired, nothing lent; generation advances) | V | V | V | **free** | V |
| `exhausted` (as debt_paid when the generation is u32_max) | V | V | V | **retired** | V |

### Receive direction (`ReceiveDirection`, 9 states, 13 events)

| State | Meaning |
|---|---|
| `closed` | not open (or send-only) |
| `armed` | waiting for a readable edge |
| `ready` | reading until would-block |
| `full` | window full: reads paused (WOULD_BLOCK as a state) |
| `probe_lent` | Windows: zero-byte probe holds the receive record |
| `read_lent` | Windows: a read pended; record and window range lent |
| `cancelling` | closed while lent; waiting for the packet |
| `ended` | peer closed its sending |
| `failed` | host error, code kept |

| Event (cause) | `closed` | `armed` | `ready` | `full` | `probe_lent` | `read_lent` | `cancelling` | `ended` | `failed` |
|---|---|---|---|---|---|---|---|---|---|
| `start` (the stream opened) | **ready** | V | V | V | V | V | V | V | V |
| `edge` (readable edge (epoll, kqueue, poll)) | i | **ready** | **ready** | i | V | V | i | i | i |
| `would_block` (EAGAIN or WSAEWOULDBLOCK) | V | V | **armed** | V | V | V | V | V | V |
| `window_full` (no room and no compaction possible) | V | V | **full** | V | V | V | V | V | V |
| `room_returned` (every grant retired) | i | i | i | **ready** | i | i | i | i | i |
| `probe_issued` (Windows: nothing to read; zero-byte read pended) | V | V | **probe_lent** | V | V | V | V | V | V |
| `read_pended` (Windows: a Peek-sized read pended) | V | V | **read_lent** | V | V | V | V | V | V |
| `lent_completed` (Windows: the lent record's packet) | V | V | V | V | **ready** | **ready** | V | V | V |
| `peer_ended` (read of 0, ERROR_BROKEN_PIPE) | V | V | **ended** | V | **ended** | **ended** | V | V | V |
| `host_failed` (any other host error) | V | V | **failed** | V | **failed** | **failed** | V | V | V |
| `close` (the stream closes) | i | **closed** | **closed** | **closed** | O | O | i | **closed** | **closed** |
| `cancel_lent` (CancelIoEx issued for the lent record) | V | V | V | V | **cancelling** | **cancelling** | V | V | V |
| `lent_returned` (the cancelled record's packet) | V | V | V | V | V | V | **closed** | V | V |

### Send direction (`SendDirection`, 8 states, 12 events)

| State | Meaning |
|---|---|
| `closed` | not open (or receive-only) |
| `idle` | nothing published |
| `pending` | published tickets to write |
| `blocked` | kernel buffer full: waiting for the writable edge (WOULD_BLOCK as a state) |
| `write_lent` | Windows: a write pended; record and lane range lent |
| `cancelling` | closed while lent; waiting for the packet |
| `ended` | peer gone |
| `failed` | host error, code kept |

| Event (cause) | `closed` | `idle` | `pending` | `blocked` | `write_lent` | `cancelling` | `ended` | `failed` |
|---|---|---|---|---|---|---|---|---|
| `start` (the stream opened) | **idle** | V | V | V | V | V | V | V |
| `published` (the backlog bit: a ticket was published) | i | **pending** | i | i | i | i | i | i |
| `edge` (writable edge) | i | i | i | **pending** | i | i | i | i |
| `drained` (every published ticket written) | V | V | **idle** | V | V | V | V | V |
| `would_block` (a write took less than offered (EAGAIN)) | V | V | **blocked** | V | V | V | V | V |
| `write_pended` (Windows: a write pended) | V | V | **write_lent** | V | V | V | V | V |
| `lent_completed` (Windows: the lent write's packet) | V | V | V | V | **pending** | V | V | V |
| `peer_gone` (EPIPE, ERROR_NO_DATA, ERROR_BROKEN_PIPE) | V | V | **ended** | V | **ended** | V | V | V |
| `host_failed` (any other host error) | V | V | **failed** | V | **failed** | V | V | V |
| `close` (the stream closes) | i | **closed** | **closed** | **closed** | O | i | **closed** | **closed** |
| `cancel_lent` (CancelIoEx issued for the lent write) | V | V | V | V | **cancelling** | V | V | V |
| `lent_returned` (the cancelled write's packet) | V | V | V | V | V | **closed** | V | V |

### Send lane (`Lane`, 4 states, 7 events)

| State | Meaning |
|---|---|
| `free` | its bit is set in the gate word |
| `claimed` | a producer encodes into it |
| `published` | the waiter's, to write |
| `lent` | Windows: in a pending write |

| Event (cause) | `free` | `claimed` | `published` | `lent` |
|---|---|---|---|---|
| `claim` (the producer's compare-exchange took the bit) | **claimed** | V | V | V |
| `publish` (the producer published a message using it) | V | **published** | V | V |
| `release_unused` (the producer gives back a lane its message did not need) | V | **free** | V | V |
| `lend` (Windows: a pending write holds its bytes) | V | V | **lent** | V |
| `returned` (Windows: the pending write's packet) | V | V | V | **published** |
| `written` (its part of the message was written) | V | V | **free** | V |
| `discard` (the stream closed before it was written) | V | V | **free** | V |

### Listener (`ListenerMachine`, 5 states, 7 events)

| State | Meaning |
|---|---|
| `closed` | unused |
| `listening` | POSIX: registered for readable; Windows: between instances |
| `accept_lent` | Windows: ConnectNamedPipe holds the accept record |
| `cancelling` | closed while lent; waiting for the packet |
| `failed` | host error |

| Event (cause) | `closed` | `listening` | `accept_lent` | `cancelling` | `failed` |
|---|---|---|---|---|---|
| `start` (the listener opened) | **listening** | V | V | V | V |
| `accept_issued` (Windows: ConnectNamedPipe pended) | V | **accept_lent** | V | V | V |
| `accept_completed` (Windows: its packet, or ERROR_PIPE_CONNECTED) | V | V | **listening** | V | V |
| `host_failed` (a host error) | V | **failed** | **failed** | V | V |
| `close` (the listener closes) | i | **closed** | O | i | **closed** |
| `cancel_lent` (CancelIoEx issued for the accept record) | V | V | **cancelling** | V | V |
| `lent_returned` (the cancelled record's packet) | V | V | V | **closed** | V |


### Loop, LoopThread and Stopping

| Type | States | Calls and refusals |
|---|---|---|
| `Loop` | `empty` (default, moved from), `live` | `create` refuses limits out of range (`invalid_argument`, `HostCode::invalid_value`, five predicates in `io_loop_ic_checks.hpp`); every other call on `empty` is a requirement; a stale identity is the call's own refusal (`refused_stale`) |
| `LoopThread` | `empty`, `running` | `start` makes `running`; `loop()` and `stop()` require `running`; `stop()` moves to `empty` and returns a pending `Stopping` |
| `Stopping` | `empty`, `pending` | `join()` in `pending` joins, destroys the loop, moves to `empty`; in `empty` it returns `JoinResult::not_joinable` |

### State counts

| Machine | States | Events | Cells |
|---|---|---|---|
| `StreamLife` | 5 | 5 | 25 |
| `ReceiveDirection` | 9 | 13 | 117 |
| `SendDirection` | 8 | 12 | 96 |
| `Lane` | 4 | 7 | 28 |
| `ListenerMachine` | 5 | 7 | 35 |
| `LoopThread` | 2 | 2 (plus `start`) | 4 |
| `Stopping` | 2 | 1 | 2 |

### What GenMC checks

- `proofs/genmc/stxlib_io_lanes.c` (lane protocol): every message is
  gathered once, in ticket order, with the bytes its producer wrote
  (`message_intact`: the lane is published, the payload carries its own
  ticket and matches its slot's length); each producer's messages keep
  their order; a claim only ever takes a free lane; no lane is returned
  twice (`(old & bit) == 0`); every lane is free at the end; a close clears
  only the accepting bit; a ticket taken is always seen published
  (`published_entry`). Each broken variant must trip its one named
  assertion: a relaxed ring store and a lane returned before it is read
  trip `message_intact`; a relaxed ticket counter trips `published_entry`;
  a close by load and store trips `(old & bit) == 0`
  (tools/ic/model_checks.toml).
- `proofs/genmc/stxlib_io_cancel.c` (close against the waiter): no lost
  wake (`lost_wake == 0`); a close is acted on once however often sent; a
  readable edge after the close does not reopen receive; a close racing a
  lent probe's packet frees the slot exactly once, with the generation
  advanced once, never before the packet (`packet_taken`). Broken variants
  (posted cleared after the re-check, relaxed sleep decision, record taken
  as returned at cancel) must fail.

## 14. Measuring it

`bench/io/io_bench.cpp` (target `stxlib_io_bench`; built, never run by
ctest) runs today's path, a `PipeReader` and a `PipeWriter` on blocking
threads, and then the layer, two `LoopThread`s joined by a local endpoint,
and prints one row each:

- the headline, an MCP-sized round trip (a 200-byte request, a 1024-byte
  reply, newline-framed, one in flight) at p50, p99 and p99.9;
- system calls, wakeups and context switches per message, and CPU time per
  round trip;
- bandwidth over a 256 MiB one-way stream of 8 KiB writes, and CPU time
  per MB;
- idle wakeups and context switches per second with the connections open.

The last line is the residual, `residual io_layer-pipes`: each figure of
the layer's row less today's (negative where the layer costs less). The
layer's system calls are its own count (section 9) plus its returned
waits; today's are counted where the bench calls `read` and `write_all`.
Context switches and CPU time are the process's (getrusage; Windows counts
no switches per process, so "n/a" there).

## 15. The blocking edge (migration, 2026-11-29)

A handle a process inherits (its standard streams; a child's anonymous
pipes on Windows; a console) is synchronous and may be shared with other
processes, so it cannot be made non-blocking or registered with the
poller. `BlockingEdge` gives the loop two ordinary streams in its place:

- `start(loop, input, input_options, input_events, output, output_options,
  output_events)`. Each direction is an `open_pair`: the caller's near end
  (`input()` receive-only, `output()` send-only) and the edge's far end.
  Either handle may be -1. The edge owns both handles.
- **Reader thread.** Claims one lane on the far input, reads into it with
  one blocking call, publishes what came. A refused claim waits on the
  edge's condition for the far end's `writable` (or `ended`) event or the
  stop. At the input's end it closes the far end flushing, so the near end
  sees every byte, then the peer's end.
- **Writer thread.** The far output receives with bytes framing and granted
  delivery; its `message` event queues the grant in a ring of 32 and wakes
  the writer, which writes the bytes wholly, then retires the grant. A full
  ring answers `Take::would_block` (§5.2) and the writer resumes the stream
  as it frees room. When the far end ends (the caller closed `output()`
  and every grant is retired), the writer closes the output handle so its
  reader sees the end. A write failure closes the far end discarding; the
  near end's sends then fail, and what is queued is retired unwritten.
  The ring counts deliveries, not bytes: how much it holds depends on how
  the host splits the far end's reads (each socket read is one delivery),
  so its byte capacity is the host's. stxlib_mcp_tests'
  abort_interrupts_the_final_drain asserts against it with an 8 KiB minimum
  delivery (macOS's AF_UNIX default). A queue counted in bytes would match
  the owner's "window over slack" rule better; a candidate after the
  restructure (not changed in rollup 2).
- **Stop, then join.** `stop()` sets the stop, cancels both calls, joins
  both threads, closes the far ends discarding and closes the handles still
  open. Every wait of the two threads is ended by that cancel:
  - POSIX: each call first polls its handle and a wake pipe; cancel writes
    the wake byte. Writes are at most `PIPE_BUF`, which a pipe that reported
    `POLLOUT` takes without waiting. The handle's flags are never changed.
  - Windows: synchronous `ReadFile`/`WriteFile` with libuv's handshake. The
    thread marks `in_call`, checks `cancelled`, calls, clears `in_call`;
    the canceller sets `cancelled`, then repeats `CancelSynchronousIo` on
    the thread's duplicated handle while `in_call` is marked. Both sides are
    sequentially consistent, so the loop ends once the host honours the
    cancel (one pass for pipes and files). A console read's cancellation is
    not confirmed at a pin (risk).
- **Finish.** `finish()` is `stop()` for a process about to exit whose
  output's reader must get every byte (the attach bridge after the program
  closed): it ends the reader's wait at once (the same cancel), then joins
  the writer, which ends when it has written everything the output stream
  was sent and the stream's end arrived (the caller closed it flushing, or
  stopped the loop), or when the output broke; then `stop()`. A reader of
  the output that never reads holds that join, which only `stop()` from
  another thread ends: the one wait here its owner's own thread cannot end,
  registered with the wait rule (`stxc-wait: drain`). `drain()` is
  `finish()` without the `stop()`, for an owner whose escalation runs on
  another thread: `interrupt()` from that thread ends the drain as `stop()`
  would (both threads cancelled, the rest retired unwritten), and the
  owner then calls `stop()` itself. The MCP server's own edge drains this
  way after its output stream's flushing close (the near end's `ended`
  arrives once the far end has the bytes, not once they are written), and
  `abort()` interrupts it.
- **Lifetime.** The state block is shared by `stop()` and the two far
  ends' `ended` events and freed by the last, so `stop()` never needs the
  loop served. It must run while the loop is open (before
  `LoopThread::stop()` or the loop's destruction); `Loop::run` delivers the
  far ends' `ended` events as it shuts down.
- Callers: MCP over `PipeReader`/`PipeWriter` (`Server::start`), the attach
  bridge's standard streams, and `Child::read_output`, whose captured pipe
  an edge reads on a loop of the call's own; the overload with a `Context`
  ends the read when the context ends, so a grandchild holding the pipe
  holds only a caller who chose none. It blocks on the read's condition
  with the context's deadline as its timeout (none when the context has
  none), and the context's cancel wakes it through a `ContextWaiter`
  (channels.hpp): no 10 ms slices.
- Direct by ruling (2026-11-29), not migrated: `PipeReader::read` and
  `PipeWriter::write_all` are the test and tool peer, whose blocked call
  the other end ends (the baseline's `peer` lines); a caller that must stop
  hands the handle to an edge. The console's standard streams are written
  directly as `fail_fast`'s last word (`runtime`); `read_console_line`
  moves later.

- *Waits bounded by a Context* (migration 2026-11-29, STXlib 1.1): a
  context wakes its waiters. A waiter registers a `ContextWake` on the
  context and each ancestor (`ContextWaiter`) before it checks `done()`
  and blocks; the first `cancel` calls every registered wake under the
  context's waiter lock. The end is sticky and read after registering,
  so no wake is lost (GenMC: `proofs/genmc/stxlib_context_wake.c`, with
  the broken order that checks first). Channel sends and receives,
  `select_receivable` and `Child::read_output` block on their own event
  plus that wake; the deadline, where a caller set one, is the wait's
  timeout. `context_poll_interval` is no longer used.

## 16. The wait rule (STXC-CONC-W)

The I/O migration's gate (`tools/check_wait_rules.py`, in STXlib and
GUI.Forms alike; redrafted 2026-11-29 from the blocking-wait sweep's
section 4):

1. Every blocking wait can be ended by its owner: the stop reaches the
   layer that blocks (never queued behind the operation it stops), is
   sticky and read before blocking, and a stopped result ends the wait.
2. Lifetimes are structured: stop, then join. Abandoning a thread is the
   registered exception.
3. No thread waits on its own waker (section 3).
4. No raw blocking I/O call outside this layer's backends
   (`src/hosted/*/io_*.cpp`): a pipe, socket, FIFO or child stream is a
   Loop's stream, or a BlockingEdge's when the handle is inherited and
   synchronous.

The lint finds the blocking primitives (synchronous `ReadFile`/`WriteFile`,
`INFINITE` waits, `GetOverlappedResult(..., TRUE)`, `FlushFileBuffers`,
`ConnectNamedPipe` without `OVERLAPPED`, POSIX descriptor calls, `waitpid`
without `WNOHANG`, pthread joins and waits, dispatch waits for ever,
`dispatch_sync`, `waitUntilDone:YES`, `CFRunLoopRun`, `XNextEvent`,
`SendMessage`, `getaddrinfo`, host modal loops, Xlib round trips,
`WaitForVBlank`, every `join()`) and fails on each one that carries no
`// stxc-wait: <class> <reason>` and is not in the shrink-only baseline
(`tools/wait_baseline.txt`). It runs as the `stxlib_wait_rules` test.
