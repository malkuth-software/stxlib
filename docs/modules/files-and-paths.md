# Files and paths

Headers: `include/stxlib/path.hpp`, `include/stxlib/files.hpp`. Namespace:
`stxlib`. Capability: `Capability::files`. Tests: `tests/path_tests.cpp`,
`tests/path_names_exhaustive.cpp`, `tests/files_tests.cpp`.

`Path` is the program's one path type, the same on every host. The files
module opens, reads, writes, lists and replaces files named by a `Path`,
with every host error mapped onto the same records.

## When to use it

- Naming files: `Path::parse` (and `join`, `parent`, `file_name`,
  `extension`). Path is pure computation and touches no filesystem.
- Reading or writing a whole file: `read_file`, `write_file`.
- Streaming: `File::open`, `read`, `write_all`, `sync`, `close`.
- Directories: `list_directory`, `create_directory`, `create_directories`,
  `remove`, `remove_tree`, `rename`, `copy_file`, `inspect`.
- Well-known places: `temporary_directory`, `working_directory`,
  `known_directory`, `absolute`, `resolve`.

## Paths

A path's text is UTF-8 with `/` separators, validated and normalized when
it is made. The root is `/`, a drive (`X:/`, always upper case) or none
(relative). Repeated `/` collapse, `.` segments vanish, a `..` removes the
segment before it, and a trailing `/` is dropped. A `..` above an absolute
root is refused, never dropped. `\` and `:` (outside a drive root) are
refused, because hosts disagree on them.

Every host name is reachable. A Windows name with unpaired surrogates, or a
POSIX name with bytes that are not UTF-8 (or with `\` or `:`), is carried
losslessly as WTF-8, and each conversion round trip is exact
(`from_posix_name`/`posix_name`, `from_windows_name`/`windows_name`).
`display()` shows such text with U+FFFD. Comparison is by bytes; a
case-insensitive or normalizing file system may still treat two unequal
paths as one file.

## Durability and atomic replace

`write_file` replaces a file through a uniquely named temporary in the same
directory: written, flushed as asked, then renamed over the target.

| `Durability` | After a crash |
|---|---|
| `none` | the target may hold the old content, the new, or (on hosts that do not order data before renames) an empty or partial file |
| `ordered` | the old content or the new, whole; the replacement itself may be lost |
| `durable` | the new content, once `write_file` returns (the rename is made durable too) |

`Capability::atomic_replace` reports whether the final rename is atomic on
this host: true on POSIX hosts, false on Windows, which does not document
`MoveFileExW` as atomic.

## Guarantees

- **Failure.** Every operation returns an `OperationStatus` or
  `OperationResult`; none throws or aborts for a filesystem condition. Host
  errors map onto the same kinds and codes on every host (`not_found`,
  `already_exists`, `permission_denied`, `limit_exceeded` with `no_space`,
  and so on), with the host's own code kept as the foreign code.
  Exhaustion of STXlib's buffers is `out_of_memory`.
- **Bounded reads.** `read_file` and `list_directory` take a caller limit
  and refuse larger content before allocating for it.
- **Same results everywhere.** `list_directory` returns entries sorted by
  their path text's bytes, so every host lists a directory in the same
  order. Times are Unix time (`WallTime`) on every host.
- **Binary only.** Files are bytes; text encodings are the caller's.
- **Safe copies.** `copy_file` copies only the ordinary permission bits by
  default; setuid, setgid and sticky bits only when asked
  (`CopyPermissions::with_special_bits`). It refuses to copy a file onto
  itself.
- **Paths are bounded.** A path holds at most `maximum_path_bytes` (98,304)
  bytes; longer text is refused before anything is allocated.
- **Threads.** Operations on distinct `File` objects may run on any
  threads. Nothing here makes a sequence of operations atomic against other
  programs.

## Example

```cpp
#include <stxlib/files.hpp>

stxlib::OperationResult<stxlib::Path> made = stxlib::Path::parse(stxlib::TextView("settings/window.xml"));
if (made.failed()) return;
const stxlib::Path& path = *made.value();

stxlib::OperationResult<stxlib::Buffer<stxlib::Byte>> read = stxlib::read_file(path, 1024 * 1024);
// ... change the bytes ...
const stxlib::OperationStatus saved = stxlib::write_file(path, bytes, stxlib::Durability::durable);
```

## Limits

- UNC names (`//server/share`) are not supported: their leading `//`
  collapses.
- POSIX hosts report drive roots unsupported.
- On Emscripten's JavaScript file system (MEMFS and IDBFS), a name that is
  not UTF-8 is refused.
- `File`'s destructor discards a close failure; call `close()` where that
  failure matters.
