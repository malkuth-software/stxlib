#!/usr/bin/env python3
"""The wait-rule gate (STXC-CONC-W, redrafted for the I/O migration,
2026-11-29): every blocking wait can be ended by its owner.

The rule:
  1. Every blocking wait can be ended by its owner: a wait on another
     thread, a process, a device or a peer has a stop that reaches the layer
     that blocks (never queued behind the operation it stops), sticky and
     read before blocking; a stopped result ends the wait and is not
     retried as transient.
  2. Lifetimes are structured: whoever starts a thread or an operation
     stops it and then joins it (stop, then join); a join with no stop that
     reaches the joined thread's waits is a finding. Abandoning a thread is
     the registered exception, never the default.
  3. No waiting on one's own waker: a thread never waits for an event only
     it can raise (the loop's thread never waits on a producer; an event
     never waits on another thread).
  4. No raw blocking I/O call outside the I/O layer's backends: pipes,
     sockets, FIFOs and child streams go through STXlib's io layer (a
     Loop's streams, or a BlockingEdge for an inherited synchronous handle).

This tool checks the part a reader of the source can check: it finds the
primitives that block without an owner's stop (the blocking-wait sweep of
2026-11-29, section 4) and fails on each one that is not registered.

A site is registered in one of two ways:
  - in the source, a comment on its line or the line above:
        // stxc-wait: <class> <reason>
  - in the baseline file: `<path> <primitive> <count> <class> <reason>`, one
    line per file and primitive, for the sites known when the gate began.
    The baseline only shrinks: a run fails on a finding past its line's
    count (unlisted) and on a line whose count is above the findings
    (stale: lower it, or run --write-baseline, which never raises one).

Classes: host-idle (the event loop's own wait), host-modal (a modal loop the
user ends), host-unbounded (a host call with no deadline: Xlib round trips,
cross-process COM, getaddrinfo, driver waits), worker-idle (an idle wait on
a sticky stop flag read under the wait's lock), lock, disk (local disk and
procfs), runtime (the language runtime's own), abandoned (a thread
explicitly abandoned), join (stop then join, the stop named in the reason),
peer (a wait on a peer the program ends another way, named in the reason),
legacy-io (raw blocking I/O awaiting its move onto the io layer), drain (a
last write the owner's thread waits for, ended by a stop from another).

The reader is lexical: it strips comments and strings, finds each
primitive's call and reads its arguments to the closing parenthesis. It
never runs the preprocessor, so both sides of an #if are read.

Usage:
  python3 -B tools/check_wait_rules.py [--root DIR] [--baseline FILE]
      [--exclude GLOB ...] [--write-baseline] [--list] PATH...
"""

import argparse
import fnmatch
import re
import sys
from pathlib import Path

CLASSES = (
    "host-idle", "host-modal", "host-unbounded", "worker-idle", "lock", "disk", "runtime", "abandoned", "join",
    "peer", "legacy-io", "drain",
)

SOURCE_SUFFIXES = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".mm", ".m")

REGISTRATION = re.compile(r"//\s*stxc-wait:\s*(\S+)\s+\S")

# A file whose includes say it calls the POSIX descriptor functions.
POSIX_IO_HEADERS = re.compile(r"#\s*include\s*<(unistd\.h|sys/socket\.h|poll\.h|sys/un\.h)>")


def last_argument(arguments):
    """The text after the last top-level comma, trimmed."""
    depth = 0
    start = 0
    for index, character in enumerate(arguments):
        if character in "([{":
            depth += 1
        elif character in ")]}":
            depth -= 1
        elif character == "," and depth == 0:
            start = index + 1
    return arguments[start:].strip()


def null_last(arguments):
    return last_argument(arguments) in ("nullptr", "NULL", "0")


# Each primitive: its name, the pattern of its call's name (the call's
# arguments follow the match), a test of the arguments (None: every call),
# whether it applies only in a file that includes the POSIX I/O headers, the
# class a seeded baseline line gets, and the reason it gets.
PRIMITIVES = (
    ("win-sync-io", re.compile(r"\b(?:ReadFile|WriteFile)\s*\("), null_last, False, "legacy-io",
     "synchronous ReadFile/WriteFile; moves onto the io layer"),
    ("win-infinite-wait",
     re.compile(r"\b(?:WaitForSingleObject(?:Ex)?|WaitForMultipleObjects(?:Ex)?|MsgWaitForMultipleObjects(?:Ex)?|"
                r"SleepConditionVariable(?:CS|SRW))\s*\("),
     lambda arguments: "INFINITE" in arguments, False, "host-idle", "a wait with INFINITE"),
    ("win-overlapped-wait", re.compile(r"\bGetOverlappedResult\s*\("),
     lambda arguments: last_argument(arguments) == "TRUE", False, "peer",
     "GetOverlappedResult waiting; the peer or CancelIoEx ends it"),
    ("win-flush-pipe", re.compile(r"\bFlushFileBuffers\s*\("), None, False, "peer",
     "FlushFileBuffers waits for the reader"),
    ("win-connect-pipe", re.compile(r"\bConnectNamedPipe\s*\("), null_last, False, "peer",
     "ConnectNamedPipe without OVERLAPPED"),
    ("posix-io", re.compile(r"(?<![\w.>])(?:::)?(?:read|write|recv|send|accept|connect)\s*\("), None, True,
     "legacy-io", "a blocking descriptor call; moves onto the io layer"),
    ("waitpid", re.compile(r"\bwaitpid\s*\("), lambda arguments: "WNOHANG" not in arguments, False, "peer",
     "waitpid without WNOHANG"),
    ("pthread-wait", re.compile(r"\bpthread_(?:join|cond_wait)\s*\("), None, False, "join",
     "a pthread join or untimed condition wait"),
    ("dispatch-wait", re.compile(r"\bdispatch_(?:semaphore|group)_wait\s*\("),
     lambda arguments: "DISPATCH_TIME_FOREVER" in arguments, False, "host-idle", "a dispatch wait for ever"),
    ("dispatch-sync", re.compile(r"\bdispatch_sync\s*\("), None, False, "host-idle", "dispatch_sync"),
    ("wait-until-done", re.compile(r"waitUntilDone:\s*YES"), None, False, "host-idle", "waitUntilDone:YES"),
    ("run-loop", re.compile(r"\bCFRunLoopRun\s*\("), None, False, "host-idle", "CFRunLoopRun"),
    ("x-next-event", re.compile(r"\bXNextEvent\s*\("), None, False, "host-idle", "XNextEvent"),
    ("send-message", re.compile(r"\bSendMessage[WA]?\s*\("), None, False, "host-unbounded",
     "SendMessage, which waits for the window's thread"),
    ("getaddrinfo", re.compile(r"\bgetaddrinfo\s*\("), None, False, "host-unbounded", "getaddrinfo"),
    ("host-modal",
     re.compile(r"\b(?:runModal(?:ForWindow|Session)?|nextEventMatchingMask|DoDragDrop|TrackPopupMenu(?:Ex)?|"
                r"MessageBox[WA]?)\b"),
     None, False, "host-modal", "a host modal loop the user ends"),
    ("x-round-trip",
     re.compile(r"\bX(?:Sync|InternAtom|GetWindowProperty|GetSelectionOwner|TranslateCoordinates|"
                r"GetWindowAttributes|QueryTree|QueryPointer|GrabPointer|GrabServer|GrabKeyboard|GetAtomName|"
                r"OpenDisplay|OpenIM|CreateIC|RRGetScreenResourcesCurrent|RRGetCrtcInfo)\s*\("),
     None, False, "host-unbounded", "an Xlib round trip (Xlib has no deadline)"),
    ("driver-wait", re.compile(r"\bWaitForVBlank\s*\("), None, False, "host-unbounded",
     "a driver wait (WaitForVBlank)"),
    ("join", re.compile(r"(?:\.join\s*\(\s*\)|\bjoin_library_thread\s*\()"), None, False, "join",
     "stop then join (the blocking-wait sweep's item 6 row)"),
)


def digit_separator(text, index):
    """Whether the quote at `index` is inside a numeric literal (1'000,
    0xFF'FF): the token before it starts with a digit."""
    start = index
    while start > 0 and (text[start - 1].isalnum() or text[start - 1] in "_'."):
        start -= 1
    return start < index and text[start].isdigit()


def strip(text):
    """`text` with comments, string and character literals blanked, line
    breaks kept, so offsets keep their line numbers."""
    out = []
    index = 0
    length = len(text)
    while index < length:
        character = text[index]
        pair = text[index:index + 2]
        if pair == "//":
            end = text.find("\n", index)
            end = length if end < 0 else end
            out.append(" " * (end - index))
            index = end
        elif pair == "/*":
            end = text.find("*/", index + 2)
            end = length if end < 0 else end + 2
            out.append(re.sub(r"[^\n]", " ", text[index:end]))
            index = end
        elif character == 'R' and text[index:index + 2] == 'R"':
            open_paren = text.find("(", index)
            delimiter = text[index + 2:open_paren]
            end = text.find(")" + delimiter + '"', open_paren)
            end = length if end < 0 else end + len(delimiter) + 2
            out.append(re.sub(r"[^\n]", " ", text[index:end]))
            index = end
        elif character in "\"'":
            # A digit separator (1'000) is not a character literal; a
            # prefixed literal (L'x', u8'x') is one.
            if character == "'" and digit_separator(text, index):
                out.append(character)
                index += 1
                continue
            end = index + 1
            while end < length and text[end] != character and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            end = min(end, length)
            closed = end < length and text[end] == character
            # An unterminated literal ends before its line break; a line
            # break inside one (after a backslash) is kept.
            inner = re.sub(r"[^\n]", " ", text[index + 1:end])
            out.append(character + inner + (character if closed else ""))
            index = end + 1 if closed else end
        else:
            out.append(character)
            index += 1
    return "".join(out)


def arguments_at(text, start):
    """The text from `start` (just past the call's open parenthesis) to its
    matching close, or to the end."""
    depth = 1
    index = start
    while index < len(text) and depth > 0:
        if text[index] == "(":
            depth += 1
        elif text[index] == ")":
            depth -= 1
        index += 1
    return text[start:index - 1]


def registered(lines, line_number):
    """The class a `stxc-wait:` comment on the line or the line above
    names, or None."""
    for number in (line_number, line_number - 1):
        if 1 <= number <= len(lines):
            found = REGISTRATION.search(lines[number - 1])
            if found:
                return found.group(1)
    return None


def scan_file(path, text):
    """Every finding in one file: (line, primitive, registration class or
    None)."""
    stripped = strip(text)
    raw_lines = text.split("\n")
    posix_io = POSIX_IO_HEADERS.search(text) is not None
    findings = []
    for name, pattern, test, posix_only, _, _ in PRIMITIVES:
        if posix_only and not posix_io:
            continue
        for match in pattern.finditer(stripped):
            arguments = ""
            if stripped[match.end() - 1:match.end()] == "(":
                arguments = arguments_at(stripped, match.end())
            if test is not None and not test(arguments):
                continue
            # A definition or declaration of a function of that name is no
            # call: the token before it is a type, not an operator.
            if name == "posix-io":
                before = stripped[:match.start()].rstrip()
                if before.endswith("::"):
                    # A qualified name (Class::read) is a member, not the
                    # system's; only the global :: names it.
                    qualifier = before[:-2].rstrip()
                    if qualifier and (qualifier[-1].isalnum() or qualifier[-1] in "_>"):
                        continue
                elif before and (before[-1].isalnum() or before[-1] in "_&*>") and not before.endswith("return"):
                    continue
            line = stripped.count("\n", 0, match.start()) + 1
            findings.append((line, name, registered(raw_lines, line)))
    return findings


def read_baseline(path):
    """{(file, primitive): [count, class, reason]}, and the problems in it."""
    entries = {}
    problems = []
    if path is None or not path.exists():
        return entries, problems
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        parts = line.split(None, 4)
        if len(parts) < 5 or not parts[2].isdigit():
            problems.append(f"{path}:{number}: a line is `<path> <primitive> <count> <class> <reason>`")
            continue
        if parts[3] not in CLASSES:
            problems.append(f"{path}:{number}: unknown class {parts[3]}")
            continue
        entries[(parts[0], parts[1])] = [int(parts[2]), parts[3], parts[4]]
    return entries, problems


def write_baseline(path, entries, counts, header):
    lines = [header] if header else []
    for key in sorted(set(entries) | set(counts)):
        count = counts.get(key, 0)
        if key in entries:
            count = min(count, entries[key][0])
            if count == 0:
                continue
            klass, reason = entries[key][1], entries[key][2]
        else:
            primitive = next(p for p in PRIMITIVES if p[0] == key[1])
            klass, reason = primitive[4], primitive[5]
        lines.append(f"{key[0]} {key[1]} {count} {klass} {reason}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def gather(root, paths, excludes):
    files = []
    for given in paths:
        path = Path(given)
        if not path.is_absolute():
            path = root / path
        if not path.exists():
            raise SystemExit(f"check_wait_rules: no such path {given}")
        candidates = [path] if path.is_file() else sorted(p for p in path.rglob("*") if p.is_file())
        for candidate in candidates:
            if candidate.suffix not in SOURCE_SUFFIXES:
                continue
            relative = candidate.resolve().relative_to(root.resolve()).as_posix()
            if any(fnmatch.fnmatch(relative, pattern) for pattern in excludes):
                continue
            files.append((relative, candidate))
    return files


BASELINE_HEADER = (
    "# The wait-rule gate's baseline (tools/check_wait_rules.py): the blocking waits known when the gate began, "
    "per file and primitive, with their class and reason. Shrink-only: lower or drop a line as a wait moves onto "
    "the io layer or gains a stop that reaches it; never raise or add one (register a new site in its source with "
    "`// stxc-wait: <class> <reason>`)."
)


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--root", default=".")
    parser.add_argument("--baseline")
    parser.add_argument("--exclude", action="append", default=[])
    parser.add_argument("--write-baseline", action="store_true")
    parser.add_argument("--list", action="store_true", help="print every finding, registered or not")
    parser.add_argument("paths", nargs="+")
    options = parser.parse_args(argv)
    root = Path(options.root)
    baseline_path = Path(options.baseline) if options.baseline else None
    if baseline_path is not None and not baseline_path.is_absolute():
        baseline_path = root / baseline_path
    entries, problems = read_baseline(baseline_path)
    counts = {}
    registered_count = 0
    for relative, path in gather(root, options.paths, options.exclude):
        text = path.read_text(encoding="utf-8", errors="replace")
        for line, primitive, klass in scan_file(relative, text):
            if options.list:
                print(f"{relative}:{line}: {primitive} {klass or '-'}")
            if klass is not None:
                if klass not in CLASSES:
                    problems.append(f"{relative}:{line}: stxc-wait names an unknown class {klass}")
                registered_count += 1
                continue
            key = (relative, primitive)
            counts[key] = counts.get(key, 0) + 1
    if options.write_baseline:
        if baseline_path is None:
            raise SystemExit("check_wait_rules: --write-baseline needs --baseline")
        seeding = not baseline_path.exists()
        write_baseline(baseline_path, entries if not seeding else {}, counts, BASELINE_HEADER)
        print(f"check_wait_rules: wrote {baseline_path}")
        return 0
    for key, count in sorted(counts.items()):
        allowed = entries.get(key, [0])[0]
        if count > allowed:
            problems.append(f"{key[0]}: {count - allowed} unregistered {key[1]} wait(s) (baseline {allowed}); "
                            f"give each a stop that reaches it, or register it: // stxc-wait: <class> <reason>")
    for key, entry in sorted(entries.items()):
        if counts.get(key, 0) < entry[0]:
            problems.append(f"{key[0]}: the baseline's {key[1]} {entry[0]} is stale (found {counts.get(key, 0)}); "
                            f"lower it")
    baseline_sites = sum(entry[0] for entry in entries.values())
    for problem in problems:
        print(problem)
    print(f"check_wait_rules: {sum(counts.values())} baseline site(s) found of {baseline_sites} listed, "
          f"{registered_count} registered in the source; {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
