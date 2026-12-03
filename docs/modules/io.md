# I/O: streams over pipes and sockets

Header: `include/stxlib/io.hpp`. Namespace: `stxlib::io`. Tests:
`tests/io_tests.cpp`, `tests/io_machines_tests.cpp`. Specification:
[the I/O layer](../dev/io_layer.md), which is normative; this page is the
short version.

Byte streams over pipes, local endpoints and sockets, served by one waiter
per loop. STXlib's MCP server (`mcp.hpp`) runs on it.

## When to use it

- A program that talks to other processes over pipes or a local endpoint,
  or to the network over TCP.
- A dedicated I/O thread beside a user interface: `LoopThread`.
- A headless program that serves its loop on its main thread: `Loop::run`.
- Handles a loop cannot wait on (Windows synchronous handles, POSIX
  terminals and files): `BlockingEdge`.

## Shape

- A `Loop` owns a fixed table of streams and listeners, every receive
  window and every send lane, all allocated by `create` and never after.
- One thread at a time serves the loop: `serve` (one pass) or `run` (until
  `stop`).
- Producers on any thread claim a send lane, encode in place and publish;
  the waiter writes published lanes in ticket order with one gathered write.
- Received messages reach the stream's events on the waiter, as a view
  (`Delivery::in_place`) or as a grant a consumer on any thread retires
  (`Delivery::granted`). A consumer that cannot take a message answers
  `Take::would_block`; the message stays and receiving pauses until
  `resume`.
- Local endpoints (`listen_local`, `connect_local`) admit only the same
  user's processes, in both directions.
- Each stream is a declared state machine (`LifeState`, `ReceiveState`,
  `SendState`).

## Guarantees

- **Nothing waits on a peer.** A full lane pool is
  `SendResult::would_block`, a full receive window pauses reads, and a full
  kernel buffer waits for the writable edge. No mandatory deadlines: waits
  end by construction.
- **Memory.** Fixed at `create`: streams times (receive window plus lanes
  times lane bytes), plus small records. Defaults (`LoopLimits`): 64
  streams, 4 listeners, 8 lanes of 8 KiB, a 64 KiB receive window.
- **Identity.** A `StreamId` is a slot and a generation that is never
  reused, so a stale identity cannot reach a new stream.
- **Failure.** Every call is `noexcept` and returns a result. `create`
  fails with `invalid_argument` for limits out of range, `limit_exceeded`
  when sizes overflow, `out_of_memory`, `unsupported` where the host has no
  backend (Emscripten), and `foreign_failure` when the poller cannot be
  made. Events must return: no `longjmp`, no unwinding.
- **No platform types.** Handles are carried as `i64` (descriptors on
  POSIX hosts, `HANDLE` or `SOCKET` values on Windows).

## Example: a dedicated I/O thread

```cpp
#include <stxlib/io.hpp>

stxlib::OperationResult<stxlib::io::LoopThread> started =
    stxlib::io::LoopThread::start(stxlib::io::LoopLimits{}, ui_wake);
if (started.failed()) return;
stxlib::io::LoopThread io = static_cast<stxlib::OperationResult<stxlib::io::LoopThread>&&>(started).take_value();
// Open streams through io.loop() from any thread; stop with io.stop().join().
```

## Limits

- At most 16 lanes per stream (the gate word's free mask).
- No backend on Emscripten.
- Local endpoints are per user by design; there is no way to open one to
  other users.
