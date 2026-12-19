# Platform services

Headers: `capabilities.hpp`, `clocks.hpp`, `local_time.hpp`, `console.hpp`,
`environment.hpp`, `events.hpp`, `children.hpp`, `desktop.hpp`,
`process.hpp`, `terminal.hpp`, `pipes.hpp`, `wake.hpp`, `library.hpp`,
`images.hpp`, `stack_trace.hpp`, `web.hpp`, `surface.hpp`, `channels.hpp`,
`mcp.hpp`, `dbus.hpp`, `dbus_connection.hpp` (all under `include/stxlib/`). Files and paths, threads, entropy
and I/O have pages of their own: [files and paths](files-and-paths.md),
[threads](threads.md), [random and entropy](random.md), [I/O](io.md).

## Capabilities

Each host service is a named `Capability`, and `capability_supported` says
whether this build on this host provides it. Ask before relying on one: an
operation of a capability that is not provided fails with
`ErrorKind::unsupported`, never in a host-specific way. Host families:
macOS, glibc and musl (POSIX), Windows (UCRT), FreeBSD, and Emscripten
(browsers and Node). Every failure is an `ErrorRecord` with the host's code
kept as the foreign code.

## Time

- **Clocks** (`clocks.hpp`): `IntervalTime` stops while the machine is
  suspended (for timeouts, waits, frame pacing and measurement; every timed
  wait in STXlib uses it); `ElapsedTime` keeps counting through suspension
  (for "how long ago" and expiry). Both never go backwards; they are
  distinct types so they cannot be mixed. `WallTime` is Unix time.
- **Time zones** (`local_time.hpp`): zones come from the IANA database
  compiled into STXlib, so a zone's rules, and a local time, are the same on
  every host; the host supplies only the zone's name (`TZ`, or the system
  setting). Calendar arithmetic is in [other algorithms](algorithms.md).

## Process and terminal

- **Console** (`console.hpp`): standard output, error and input as UTF-8 on
  every host (a Windows console through its UTF-16 API). Writes are
  unbuffered and whole; concurrent calls never interleave within one call.
- **Environment** (`environment.hpp`): names limited to the portable set
  (a letter or `_`, then letters, digits and `_`); values UTF-8 on every
  host; calls serialize with one another in every module.
- **Process events** (`events.hpp`): an `EventWatch` records interrupt,
  terminate, hangup, resize and suspend as they arrive, and the program
  collects them with `take()`, so no program code runs in a signal handler.
- **Child processes** (`children.hpp`): a child starts from a program and an
  argument list, never through a shell, so arguments cannot inject commands.
  On Windows, `.bat` and `.cmd` programs are refused, since the host would
  reinterpret their arguments.
- **Exit tasks** (`process.hpp`): `atexit` with a context; a task
  registered in any module runs once.
- **Raw terminal** (`terminal.hpp`): the terminal's size, and raw mode for
  full-screen programs, with virtual-terminal sequences on Windows too.
- **Desktop** (`desktop.hpp`): open a link or file with the desktop's
  handler, reveal a file, find the current executable.
  `open_link_with_desktop` accepts only `http`, `https` and `mailto` and
  refuses every path, so a target taken from content cannot run a program.

## Streams and waking

- **Anonymous pipes** (`pipes.hpp`): one-way byte streams with no name, and
  the standard streams claimed for a protocol (the MCP transport). Every
  descriptor is close-on-exec or not inheritable; a write to a closed
  reader fails as `stream_closed` and never raises a signal.
- **Wake channel** (`wake.hpp`): a flag any thread (and a POSIX signal
  handler) can raise, which an event loop waits on with its own handles.
- **Tasks and channels** (`channels.hpp`): a few long-lived threads with one
  job each (`TaskGroup`), bounded channels between them with `select`, and
  contexts with deadlines and cancellation, in the manner of Go. Every wait
  answers a `ChannelStatus`.
- **MCP server** (`mcp.hpp`, target `stxlib::mcp`): JSON-RPC 2.0, one
  message per line, over two streams of the [I/O layer](io.md). Tools are
  bound with a schema; arguments are validated before the handler runs and
  structured results before they are sent. Tools, resources, prompts,
  progress, cancellation and change notifications. No HTTP.
- **D-Bus client** (`dbus.hpp`, `dbus_connection.hpp`, target
  `stxlib::dbus`): the wire format (every type, header fields, the
  specification's limits on length and depth), SASL EXTERNAL, Hello, method
  calls and their replies, signals with match rules, and calls to our own
  objects, over a stream of the [I/O layer](io.md). `Connection` is a pure
  state machine; `Bus` moves its bytes over a loop the program serves.
  Addresses `unix:path=` and, on Linux, `unix:abstract=`. No libdbus, GLib
  or GObject. GUI.Forms reads the desktop portal and `org.a11y.Status`, and
  publishes AT-SPI, through it.

## Images, libraries and traces

- **Shared libraries** (`library.hpp`): load a library by absolute path or
  system name and find its symbols; a `Library` holds one reference to the
  loaded image.
- **Loaded images** (`images.hpp`): which image and nearest symbol hold an
  address, and the named data regions images carry.
- **Stack traces** (`stack_trace.hpp`): the calling thread's return
  addresses by STXlib's own frame-pointer walk on POSIX hosts (the same
  whichever C library is beside it), with the unwinder as fallback;
  `RtlCaptureStackBackTrace` on Windows; none on Emscripten.

## Web and appliance

- **Web storage** (`web.hpp`): on Emscripten, file volumes that outlive a
  page (memory, IndexedDB, the origin-private file system), each with the
  durability levels it can honour, and the close hook that saves files when
  the page closes. Elsewhere every call is unsupported.
- **Display surface** (`surface.hpp`): one surface of pixels, its input as
  events, and a present call, on the framebuffer of FreeBSD and Linux
  (`/dev/fb0`, the virtual terminal on the screen, evdev input with
  multitouch). Present copies only the damaged rows, onto a second page
  where the device pans; the terminal is put back on exit and on a crash.
  GUI.Forms' single-surface window manager drives it.

## Limits

- On Windows, resize and suspend events are unsupported, and a close,
  logoff or shutdown ends the process a few seconds after the event
  whatever the program does.
- FreeBSD has no clock that counts suspension.
- On Emscripten some capabilities are the runtime's answer at each call,
  since browsers differ.
