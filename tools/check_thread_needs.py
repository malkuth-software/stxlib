#!/usr/bin/env python3
"""The thread-needs rule: a test that needs threads or a timed wait says so,
and a build without threads skips it with the reason.

The rule (tests/threads_available.hpp is the one mechanism):
  A test program, or a phase of one, that starts a thread, a pool, a task
  group, a loop thread, a child, or a stream's device thread, or that waits
  with a deadline (wait_for, wait_until, or any call given a timeout, which
  waits on the host's futex inside the library), needs threads. Before it does, on its way from main, the
  code says so: `if (stxlib_tests::skipped_without_threads("<program>:
  <phase>")) return;`, which prints "skipped: threads off: <phase>" where
  the build has no threads (the web built with STXLIB_EMSCRIPTEN_THREADS
  OFF), or a branch on `stxlib_tests::threads_available` (a refusal checked
  where there are no threads, or a skip with its own line, as bit_identity's
  "# skipped: threads off: <item>"). A program that needs threads in every
  phase says so at the top of main. Under threads off such a phase is
  skipped with its reason and the program's single-threaded checks still
  run; it never fails, hangs or aborts for want of a thread.

This tool checks the rule for the test programs a build registers. It reads
the build's ctest registrations (ctest --show-only=json-v1), keeps the
programs some test runs, and reads each one's sources under tests/ (and the
headers they include from tests/). It fails on each way from main (or from
a function of the program's own .cpp files that no function names, such as
a case in a table) that reaches a need with no declaration before it.

The reader is lexical (tools/check_wait_rules.py's stripping: comments and
strings blanked, both sides of an #if read). It finds the function
definitions, and in each body the needs and the names of the program's
other functions. A function needs threads when, before its first
declaration (a `skipped_without_threads` or `threads_available` in its
body), it holds a need or names a function that needs threads. A name is a
call, an address or a bare argument of the identifier (not a qualified
name that is not called, a member read or a variable), so a helper with a
common name (start, run) links every function that calls one so named:
the reading errs towards a finding.

A need that is no need (a wait whose word already differs, a zero timeout,
a deadline already past, a creation refused before any thread starts), or
a call of a helper that needs none there, is registered on its line or the
line above:
    // thread-needs: none <reason>

Usage:
  check_thread_needs.py --programs FILE --ctest CTEST --build DIR [--expect-violation]
      the build's form: FILE (written by CMakeLists.txt) has one line per
      executable, `<target>\\t<target file>\\t<source>|<source>...`; the
      programs registered in DIR's tests are read.
  check_thread_needs.py [--expect-violation] --source FILE...
      reads the files as one program, registered or not (the negative
      control's form).
With --expect-violation the run passes only when there is a finding and
each form the sources mark `// thread-needs: expected <need>` is among
them: the negative control, whose program needs threads without saying so.
Each finding names one way out of a root (main, or a case no function
names): the root's own first need, and each function it calls undeclared
that needs threads.
"""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from check_wait_rules import strip  # noqa: E402

# The needs: (name, pattern, what it needs). Each is read in a function body
# of the stripped text.
NEEDS = (
    ("thread", re.compile(r"\bThread\s*::\s*start\s*\("), "starts a Thread"),
    ("pthread", re.compile(r"\b(?:pthread_create|thrd_create)\s*\("), "a POSIX or C11 thread"),
    ("std-thread", re.compile(r"\bstd\s*::\s*(?:thread|jthread|async)\b(?!\s*::\s*hardware_concurrency)"), "a std::thread, std::jthread or std::async"),
    ("managed-thread", re.compile(r"\bManagedThread\b"), "a ManagedThread"),
    ("pool", re.compile(r"\b(?:AtomicPool|ThreadPool)\s*::\s*create\s*\("), "a pool, whose workers are threads"),
    ("task-group", re.compile(r"\bTaskGroup\b"), "a task group, whose tasks are threads"),
    ("loop-thread", re.compile(r"\bLoopThread\b"), "a loop thread"),
    ("child", re.compile(r"\bChild\s*::\s*start\s*\("), "a child, whose streams a loop thread serves"),
    ("device", re.compile(r"(?:\.|->)\s*start\s*\(\s*\)"), "starts a stream or device, which a device thread runs"),
    ("timed-wait", re.compile(r"(?:\.|->)\s*(?:wait_for|wait_until)\s*\("), "a wait with a deadline"),
)

# A call given a timeout: a member call whose arguments hold a Duration or
# an IntervalTime (`Duration::milliseconds(30)`, or a name the program
# declares as one, `wait_limit`), as BlockingStream::write(frames, timeout)
# and WakeChannel::wait(handles, timeout) are: such a call waits on the
# host's futex until its deadline (AtomicWord inside the library, where
# this reader cannot see). The members that only compute with a time are
# not calls given a timeout.
TIMED_CALL = re.compile(r"(?:\.|->)\s*([A-Za-z_]\w*)\s*\(")
TIME_TYPES = re.compile(r"\b(?:Duration|IntervalTime)\b")
TIME_DECLARATION = re.compile(r"\b(?:Duration|IntervalTime)\s*&?\s+([A-Za-z_]\w*)\b(?!\s*::)")
COMPUTING = frozenset(("after", "before", "since", "count_nanoseconds", "count_milliseconds", "count_seconds",
                       "plus", "minus", "push_back", "emplace_back", "store", "assign", "append"))
TIMED_REASON = "a call given a timeout, which waits until its deadline"

DECLARATION = re.compile(r"\b(?:skipped_without_threads|threads_available)\b")
# The negative control marks each form it holds, which must be caught.
EXPECTED = re.compile(r"//\s*thread-needs:\s*expected\s+(\S+)")
REGISTRATION = re.compile(r"//\s*thread-needs:\s*none\s+\S")
IDENTIFIER = re.compile(r"~?\b[A-Za-z_]\w*\b")
DEFINITION_NAME = re.compile(r"\b(operator\s*(?:\(\s*\)|[^\s(\w]+|\w+)|~?[A-Za-z_]\w*)\s*\(")
CLASS_HEAD = re.compile(r"\b(?:struct|class)\s+([A-Za-z_]\w*)[^;{}()]*\{")
QUOTED_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)

NOT_FUNCTIONS = frozenset((
    "if", "for", "while", "switch", "catch", "return", "sizeof", "alignof", "alignas", "decltype", "typeid",
    "static_assert", "defined", "noexcept", "throw", "new", "delete", "case", "do", "else", "requires",
    "__attribute__", "__declspec", "_Pragma", "static_cast", "reinterpret_cast", "const_cast", "dynamic_cast",
))
QUALIFIERS = frozenset(("const", "noexcept", "override", "final", "mutable", "volatile", "try"))


def matching(text, index, open_character, close_character):
    """The index just past the bracket matching the one at `index`, or -1."""
    depth = 0
    length = len(text)
    while index < length:
        character = text[index]
        if character == open_character:
            depth += 1
        elif character == close_character:
            depth -= 1
            if depth == 0:
                return index + 1
        index += 1
    return -1


def skip_space(text, index):
    while index < len(text) and text[index].isspace():
        index += 1
    return index


def body_start(text, index):
    """From just past a parameter list: the index of the body's `{` when a
    function definition follows (qualifiers, a trailing return type, a
    constructor's initializers), else -1."""
    length = len(text)
    while True:
        index = skip_space(text, index)
        if index >= length:
            return -1
        character = text[index]
        if character == "{":
            return index
        if character == "&":
            index += 1
            continue
        word = re.match(r"[A-Za-z_]\w*", text[index:])
        if word and word.group(0) in QUALIFIERS:
            index += len(word.group(0))
            after = skip_space(text, index)
            if word.group(0) == "noexcept" and after < length and text[after] == "(":
                index = matching(text, after, "(", ")")
                if index < 0:
                    return -1
            continue
        if text.startswith("->", index):
            # A trailing return type: up to the body, never past a statement.
            end = index + 2
            while end < length and text[end] not in "{;=":
                end += 1
            index = end
            continue
        if character == ":" and not text.startswith("::", index):
            return initializers_end(text, index + 1)
        return -1


def initializers_end(text, index):
    """A constructor's initializers after its `:`: `name(...)` or
    `name{...}`, separated by commas; the index of the body's `{`, or -1."""
    length = len(text)
    while True:
        index = skip_space(text, index)
        name = re.match(r"[A-Za-z_][\w:]*(?:\s*<[^;{}()]*>)?", text[index:])
        if not name:
            return -1
        index = skip_space(text, index + len(name.group(0)))
        if index >= length or text[index] not in "({":
            return -1
        index = matching(text, index, text[index], ")" if text[index] == "(" else "}")
        if index < 0:
            return -1
        index = skip_space(text, index)
        if index < length and text[index] == ",":
            index += 1
            continue
        return index if index < length and text[index] == "{" else -1


class Function:
    def __init__(self, path, name, start, end, line):
        self.path = path
        self.name = name
        self.start = start
        self.end = end
        self.line = line
        self.declared_at = None
        self.sites = []  # (offset, need, reason, line), before the declaration
        self.calls = []  # (offset, name, line), before the declaration
        self.names = set()  # every identifier of the body


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def use_of_function(body, identifier):
    """Whether an identifier can name a function: a call (`name(`), an
    address (`&name`), a bare argument (`f(a, name)`), or a class's name
    that makes one. A qualified name
    that is not called (`MachineInput::start`), a member read and a variable
    are not."""
    back = identifier.start() - 1
    while back >= 0 and body[back].isspace():
        back -= 1
    ahead = identifier.end()
    while ahead < len(body) and body[ahead].isspace():
        ahead += 1
    following = body[ahead:ahead + 1]
    # A call (`name(`, `name<T>(`); or a class's name making one
    # (`Rig rig(...)`, `InChild{...}`), which names its constructors and
    # operators.
    if following in ("(", "{", "<", "_") or following.isalpha():
        return True
    previous = body[back] if back >= 0 else ""
    if previous == "&" and not (back >= 1 and body[back - 1] == "&"):
        return True
    if previous in (".", ">", ":"):
        return False
    return following in (",", ")") and previous in ("(", ",")


def registered(lines, line_number):
    for number in (line_number, line_number - 1):
        if 1 <= number <= len(lines) and REGISTRATION.search(lines[number - 1]):
            return True
    return False


def class_scopes(stripped):
    """(start, end, name) of each class body."""
    scopes = []
    for head in CLASS_HEAD.finditer(stripped):
        end = matching(stripped, head.end() - 1, "{", "}")
        if end > 0:
            scopes.append((head.end() - 1, end, head.group(1)))
    return scopes


def time_names(stripped):
    """The names a file declares as a Duration or an IntervalTime."""
    return set(TIME_DECLARATION.findall(stripped))


def timed_calls(body, limit, times):
    """(offset, member) of each member call before `limit` given a timeout."""
    found = []
    for call in TIMED_CALL.finditer(body, 0, limit):
        member = call.group(1)
        if member in COMPUTING:
            continue
        close = matching(body, call.end() - 1, "(", ")")
        arguments = body[call.end():close if close > 0 else len(body)]
        if TIME_TYPES.search(arguments) or set(IDENTIFIER.findall(arguments)) & times:
            found.append((call.start(), member))
    return found


def functions_in(path, text, times=frozenset()):
    """The function definitions of one file, with their needs and names. A
    class's operators take the class's name, as its constructors have it:
    a use of the class reaches them. `times`: the names the program declares
    as a Duration or an IntervalTime."""
    lines = text.splitlines()
    stripped = strip(text)
    scopes = class_scopes(stripped)
    found = []
    index = 0
    while True:
        match = DEFINITION_NAME.search(stripped, index)
        if not match:
            break
        name = re.sub(r"\s+", "", match.group(1))
        open_paren = match.end() - 1
        if name in NOT_FUNCTIONS:
            index = match.end()
            continue
        close = matching(stripped, open_paren, "(", ")")
        if close < 0:
            break
        brace = body_start(stripped, close)
        if brace < 0:
            index = match.end()
            continue
        end = matching(stripped, brace, "{", "}")
        if end < 0:
            break
        if name.startswith("operator"):
            enclosing = [scope for scope in scopes if scope[0] < match.start() < scope[1]]
            if enclosing:
                name = max(enclosing, key=lambda scope: scope[0])[2]
        function = Function(path, name, brace, end, line_of(stripped, match.start()))
        body = stripped[brace:end]
        declaration = DECLARATION.search(body)
        limit = declaration.start() if declaration else len(body)
        if declaration:
            function.declared_at = line_of(stripped, brace + declaration.start())
        for need, pattern, reason in NEEDS:
            for site in pattern.finditer(body, 0, limit):
                line = line_of(stripped, brace + site.start())
                if not registered(lines, line):
                    function.sites.append((site.start(), need, reason, line))
        for offset, member in timed_calls(body, limit, times):
            line = line_of(stripped, brace + offset)
            if not registered(lines, line):
                function.sites.append((offset, "timed-call", "%s (%s)" % (TIMED_REASON, member), line))
        function.sites.sort()
        for identifier in IDENTIFIER.finditer(body):
            if not use_of_function(body, identifier):
                continue
            function.names.add(identifier.group(0))
            if identifier.start() < limit:
                line = line_of(stripped, brace + identifier.start())
                if not registered(lines, line):
                    function.calls.append((identifier.start(), identifier.group(0), line))
        found.append(function)
        index = end
    outside = []
    for need, pattern, reason in NEEDS:
        for site in pattern.finditer(stripped):
            if any(function.start <= site.start() < function.end for function in found):
                continue
            line = line_of(stripped, site.start())
            # A declaration at namespace scope (`using stxlib::TaskGroup;`,
            # a member's type) is not a use.
            statement = stripped[stripped.rfind(";", 0, site.start()) + 1:site.start()]
            if need not in ("thread", "child", "device", "timed-wait") or re.search(r"\busing\b", statement):
                continue
            if not registered(lines, line):
                outside.append((path, line, need, reason))
    return found, outside


def program_files(sources, tests_root):
    """The program's sources under tests/, and the headers they include
    from tests/, each once."""
    seen = []
    pending = [Path(source).resolve() for source in sources]
    while pending:
        path = pending.pop(0)
        if path in seen or not path.is_file():
            continue
        try:
            path.relative_to(tests_root)
        except ValueError:
            continue
        seen.append(path)
        text = path.read_text(encoding="utf-8", errors="replace")
        for include in QUOTED_INCLUDE.findall(text):
            pending.append((path.parent / include).resolve())
    return seen


def check_program(label, files):
    """Findings of one program: (path, line, message)."""
    functions = []
    findings = []
    texts = [(path, path.read_text(encoding="utf-8", errors="replace")) for path in files]
    times = set()
    for _, text in texts:
        times |= time_names(strip(text))
    for path, text in texts:
        found, outside = functions_in(path, text, frozenset(times))
        functions.extend(found)
        for where, line, need, reason in outside:
            findings.append((where, line, "%s: %s (%s) outside any function this reader finds" % (label, need, reason),
                             need))
    by_name = {}
    for function in functions:
        by_name.setdefault(function.name, []).append(function)
    # need[f]: (the first unguarded need f reaches, as a chain of names; its kind).
    need = {}
    for function in functions:
        if function.sites:
            _, kind, reason, line = function.sites[0]
            need[function] = ([(function, "%s at %s:%d (%s)" % (kind, function.path.name, line, reason))], kind)
    changed = True
    while changed:
        changed = False
        for function in functions:
            if function in need:
                continue
            for _, name, line in function.calls:
                for callee in by_name.get(name, ()):
                    if callee is not function and callee in need:
                        chain, kind = need[callee]
                        need[function] = ([(function, "%s:%d" % (function.path.name, line))] + chain, kind)
                        changed = True
                        break
                if function in need:
                    break
    named = set()
    for function in functions:
        named.update(name for name in function.names if name != function.name)
    for function in functions:
        if function not in need:
            continue
        root = function.name == "main" or (function.path.suffix != ".hpp" and function.name not in named)
        if not root:
            continue
        # Each way out of the root: its own first need, then each function
        # it calls undeclared that needs threads, once each.
        ways = []
        if function.sites:
            ways.append(need[function])
        seen = set()
        for _, name, line in function.calls:
            for callee in by_name.get(name, ()):
                if callee is function or callee not in need or id(callee) in seen:
                    continue
                seen.add(id(callee))
                chain, kind = need[callee]
                ways.append(([(function, "%s:%d" % (function.path.name, line))] + chain, kind))
        for chain, kind in ways:
            steps = " -> ".join(step.name for step, _ in chain)
            findings.append((function.path, function.line,
                             "%s: %s reaches %s, with no skipped_without_threads or threads_available before it "
                             "(tests/threads_available.hpp): %s" % (label, function.name, chain[-1][1], steps), kind))
    return findings


def registered_programs(programs_file, ctest, build):
    """(target, sources) of each program some registered, enabled test runs."""
    command = list(ctest) if isinstance(ctest, (list, tuple)) else [ctest]
    completed = subprocess.run(command + ["--show-only=json-v1"], cwd=build, stdout=subprocess.PIPE,
                               universal_newlines=True, check=True)
    listing = json.loads(completed.stdout)
    arguments = set()
    for test in listing.get("tests", ()):
        properties = {item.get("name"): item.get("value") for item in test.get("properties", ())}
        if properties.get("DISABLED") in (True, "ON", "TRUE", "1"):
            continue
        for argument in test.get("command", ()):
            arguments.add(os.path.realpath(argument))
    programs = []
    with open(programs_file, encoding="utf-8") as handle:
        for line in handle:
            fields = line.rstrip("\n").split("\t")
            if len(fields) != 3:
                continue
            target, target_file, sources = fields
            if os.path.realpath(target_file) in arguments:
                programs.append((target, [source for source in sources.split("|") if source]))
    return programs


def main(argv):
    expect_violation = "--expect-violation" in argv
    argv = [argument for argument in argv if argument != "--expect-violation"]
    tests_root = (Path(__file__).resolve().parent.parent / "tests").resolve()
    if argv[:1] == ["--source"] and len(argv) >= 2:
        sources = [Path(path).resolve() for path in argv[1:]]
        programs = [(sources[0].stem, sources)]
        # No confinement but the sources' own file system root: "/" here, the
        # drive (C:\\) on Windows, where nothing lies under "/".
        tests_root = Path(sources[0].anchor)
    elif len(argv) == 6 and argv[0] == "--programs" and argv[2] == "--ctest" and argv[4] == "--build":
        programs = registered_programs(argv[1], argv[3], argv[5])
    else:
        print(__doc__, file=sys.stderr)
        return 2
    findings = []
    expected = set()
    read = 0
    for target, sources in programs:
        files = program_files(sources, tests_root)
        if not files:
            continue
        read += 1
        findings.extend(check_program(target, files))
        for path in files:
            expected |= set(EXPECTED.findall(path.read_text(encoding="utf-8", errors="replace")))
    for path, line, message, _ in findings:
        print("%s:%d: %s" % (path, line, message))
    print("thread needs: %d programs read, %d findings" % (read, len(findings)))
    if expect_violation:
        # Each form the control marks must be caught; with no marks, any.
        caught = set(kind for _, _, _, kind in findings)
        missed = sorted(expected - caught)
        if findings and not missed:
            print("thread needs: the negative control was caught (%s)" % ", ".join(sorted(caught)))
            return 0
        print("thread needs: FAILED: the negative control was not caught%s" %
              (": " + ", ".join(missed) if missed else ""))
        return 1
    return 1 if findings else 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
