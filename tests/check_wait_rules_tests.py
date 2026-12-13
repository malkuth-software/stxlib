#!/usr/bin/env python3
"""tools/check_wait_rules.py's own tests (the wait-rule gate, STXC-CONC-W): which
calls are blocking waits, how a site is registered, and the baseline's
shrink-only check."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))

import check_wait_rules  # noqa: E402


def primitives(text):
    return [name for _, name, klass in check_wait_rules.scan_file("x.cpp", text) if klass is None]


class Primitives(unittest.TestCase):
    def test_windows_calls(self):
        self.assertEqual(primitives("ReadFile(h, b, n, &r, nullptr);"), ["win-sync-io"])
        self.assertEqual(primitives("ReadFile(h, b, n, nullptr, &overlapped);"), [])
        self.assertEqual(primitives("WaitForSingleObject(e, INFINITE);"), ["win-infinite-wait"])
        self.assertEqual(primitives("WaitForSingleObject(e, 0U);"), [])
        self.assertEqual(primitives("GetOverlappedResult(h, &o, &n, TRUE);"), ["win-overlapped-wait"])
        self.assertEqual(primitives("GetOverlappedResult(h, &o, &n, FALSE);"), [])
        self.assertEqual(primitives("FlushFileBuffers(pipe);"), ["win-flush-pipe"])
        self.assertEqual(primitives("ConnectNamedPipe(pipe, nullptr);"), ["win-connect-pipe"])

    def test_posix_calls_need_the_headers(self):
        call = "void f() { const ssize_t n = read(fd, b, 4); }"
        self.assertEqual(primitives(call), [])
        self.assertEqual(primitives("#include <unistd.h>\n" + call), ["posix-io"])
        self.assertEqual(primitives("#include <unistd.h>\nvoid f() { stream.read(b); p->write(b); }"), [])
        self.assertEqual(primitives("#include <unistd.h>\nbool read(int fd);\nbool Door::write(int) {}"), [])
        self.assertEqual(primitives("#include <unistd.h>\nint f() { return ::write(fd, b, 1); }"), ["posix-io"])

    def test_other_waits(self):
        self.assertEqual(primitives("waitpid(child, &status, 0);"), ["waitpid"])
        self.assertEqual(primitives("waitpid(child, &status, WNOHANG);"), [])
        self.assertEqual(primitives("thread.join();"), ["join"])
        self.assertEqual(primitives("panel.join(other);"), [])
        self.assertEqual(primitives("XSync(display, False);"), ["x-round-trip"])
        self.assertEqual(primitives("[panel runModal];"), ["host-modal"])
        self.assertEqual(primitives("getaddrinfo(host, port, &hints, &list);"), ["getaddrinfo"])

    def test_comments_and_strings_are_not_calls(self):
        self.assertEqual(primitives("// thread.join();\nconst char* s = \"x.join()\";"), [])

    def test_literals_keep_line_numbers(self):
        # Prefixed character literals, digit separators and unterminated
        # literals leave every line break where it was, so a site's line
        # (and the registration read beside it) is its own.
        text = "w = L'\\\\';\nc = u8'x';\nn = 1'000;\nq = 'x\n\"y\n// stxc-wait: join the flag ends it\nthread.join();"
        self.assertEqual(check_wait_rules.scan_file("x.cpp", text), [(7, "join", "join")])


class Registration(unittest.TestCase):
    def test_comment_on_the_line_or_above(self):
        above = "// stxc-wait: join stop then join: the flag ends its wait\nthread.join();"
        self.assertEqual(check_wait_rules.scan_file("x.cpp", above), [(2, "join", "join")])
        same = "thread.join(); // stxc-wait: join the thread is done"
        self.assertEqual(check_wait_rules.scan_file("x.cpp", same), [(1, "join", "join")])

    def test_unknown_class_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "a.cpp").write_text("// stxc-wait: someday later\nthread.join();\n")
            self.assertEqual(check_wait_rules.main(["--root", folder, "a.cpp"]), 1)


class Baseline(unittest.TestCase):
    def run_gate(self, source, baseline):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "a.cpp").write_text(source)
            (root / "base.txt").write_text(baseline)
            return check_wait_rules.main(["--root", folder, "--baseline", "base.txt", "a.cpp"])

    def test_listed_sites_pass(self):
        self.assertEqual(self.run_gate("t.join();\nu.join();\n", "a.cpp join 2 join stop then join\n"), 0)

    def test_a_new_site_fails(self):
        self.assertEqual(self.run_gate("t.join();\nu.join();\n", "a.cpp join 1 join stop then join\n"), 1)

    def test_a_stale_line_fails(self):
        self.assertEqual(self.run_gate("t.join();\n", "a.cpp join 2 join stop then join\n"), 1)

    def test_write_baseline_never_raises(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "a.cpp").write_text("t.join();\nu.join();\nv.join();\n")
            (root / "base.txt").write_text("a.cpp join 2 join stop then join\n")
            check_wait_rules.main(["--root", folder, "--baseline", "base.txt", "--write-baseline", "a.cpp"])
            self.assertIn("a.cpp join 2 join stop then join", (root / "base.txt").read_text())


if __name__ == "__main__":
    unittest.main()
