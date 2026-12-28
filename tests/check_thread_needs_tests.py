#!/usr/bin/env python3
"""tools/check_thread_needs.py's own tests (the thread-needs rule): which code
needs threads, where a declaration counts, how a need travels from main, and
which programs a build's registrations select."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))

import check_thread_needs  # noqa: E402


def findings(files):
    """Findings of one program made of {name: text}."""
    with tempfile.TemporaryDirectory() as directory:
        paths = []
        for name, text in files.items():
            path = Path(directory) / name
            path.write_text(text, encoding="utf-8")
            paths.append(path)
        return [finding[2] for finding in check_thread_needs.check_program("probe", paths)]


def program(body, extra=""):
    return {"probe_tests.cpp": extra + "\nvoid phase() {\n" + body + "\n}\nint main() { phase(); return 0; }\n"}


class Needs(unittest.TestCase):
    def test_each_need_is_found(self):
        for body in ("auto t = Thread::start(entry, nullptr);",
                     "std::thread worker([] {});",
                     "ManagedThread thread;",
                     "auto pool = AtomicPool::create(3);",
                     "TaskGroup group;",
                     "auto loop = io::LoopThread::start(limits, wake);",
                     "auto child = Child::start(request);",
                     "CHECK(stream.start().succeeded());",
                     "CHECK(rig->start());",
                     "CHECK(word.wait_for(5, Duration::milliseconds(20)) == WaitResult::timed_out);",
                     "word.wait_until(5, deadline);",
                     "auto quiet = channel.wait(View<i64>(), Duration::milliseconds(30));",
                     "auto wrote = stream.write(View<float>(frames.data(), frames.size()), Duration::milliseconds(30));",
                     "const Duration limit = Duration::seconds(5); CHECK(backend.wait_periods(4, limit));"):
            with self.subTest(body=body):
                self.assertEqual(len(findings(program(body))), 1)

    def test_what_is_no_need(self):
        for body in ("word.wait(4);",
                     "CHECK(group.start(&entry, &context).succeeded() || true); // a named start is a call",
                     "machine.begin();",
                     "AtomicPool empty{}; CHECK(empty.thread_count() == 0);",
                     "const IntervalTime late = IntervalTime::now().after(Duration::seconds(1)); CHECK(late.since(now) > d);",
                     "word.wait(4); ring.write(data, 4);",
                     "// Thread::start(entry, nullptr);",
                     "const char* text = \"TaskGroup group; stream.start()\";"):
            with self.subTest(body=body):
                self.assertEqual(findings(program(body)), [])

    def test_a_registered_site_is_no_need(self):
        body = ("// thread-needs: none the word already differs\n"
                "CHECK(word.wait_for(4, Duration::seconds(30)) == WaitResult::satisfied);\n"
                "CHECK(word.wait_until(4, past) == WaitResult::satisfied); // thread-needs: none past")
        self.assertEqual(findings(program(body)), [])
        self.assertEqual(len(findings(program("// thread-needs: none\nword.wait_for(5, d);"))), 1)

    def test_a_registered_call_is_no_need(self):
        text = ("int create(int count) { auto pool = AtomicPool::create(count); return 0; }\n"
                "void phase() {\n"
                "    // thread-needs: none refused before any thread starts\n"
                "    CHECK(create(0) != 0);\n"
                "}\n"
                "int main() { phase(); return 0; }\n")
        self.assertEqual(findings({"probe_tests.cpp": text}), [])
        self.assertEqual(len(findings({"probe_tests.cpp": text.replace("    // thread-needs: none refused"
                                                                         " before any thread starts\n", "")})), 1)


class Declarations(unittest.TestCase):
    def test_a_skip_before_the_need_declares_it(self):
        body = ('if (stxlib_tests::skipped_without_threads("probe: phase")) return;\n'
                "auto t = Thread::start(entry, nullptr);")
        self.assertEqual(findings(program(body)), [])

    def test_a_skip_after_the_need_does_not(self):
        body = ("auto quiet = channel.wait(View<i64>(), Duration::milliseconds(30));\n"
                'if (!stxlib_tests::skipped_without_threads("probe: woken")) { Thread::start(entry, nullptr); }')
        self.assertEqual(len(findings(program(body))), 1)

    def test_a_branch_on_threads_available_declares_it(self):
        body = ("if constexpr (!stxlib_tests::threads_available) CHECK(AtomicPool::create(1).failed());\n"
                "auto pool = AtomicPool::create(3);")
        self.assertEqual(findings(program(body)), [])

    def test_main_may_declare_for_every_phase(self):
        text = ("void phase() { TaskGroup group; }\n"
                'int main() { if (stxlib_tests::skipped_without_threads("probe")) return 0; phase(); return 0; }\n')
        self.assertEqual(findings({"probe_tests.cpp": text}), [])


class Travel(unittest.TestCase):
    def test_a_need_travels_through_helpers_and_members(self):
        text = ("struct Rig final {\n"
                "    Rig(bool follows) : backend(Setup{.rate = 48000}), follows_{follows} { open(); }\n"
                "    bool run() { return backend.start().succeeded(); }\n"
                "};\n"
                "void settle(Rig& rig) { CHECK(rig.settled()); }\n"
                "void loss(bool duplex) { Rig rig(duplex); CHECK(rig.run()); settle(rig); }\n"
                "int main() { loss(false); loss(true); return 0; }\n")
        found = findings({"probe_tests.cpp": text})
        self.assertEqual(len(found), 1)
        self.assertIn("main -> loss -> run", found[0])

    def test_a_declared_helper_stops_the_travel(self):
        text = ('void helper() { if (stxlib_tests::skipped_without_threads("probe: helper")) return; TaskGroup g; }\n'
                "void phase() { helper(); }\n"
                "int main() { phase(); return 0; }\n")
        self.assertEqual(findings({"probe_tests.cpp": text}), [])

    def test_a_case_no_function_names_is_a_root(self):
        text = ("void case_one() { TaskGroup group; }\n"
                "const Case cases[] = {{\"one\", &case_one}};\n"
                "int main(int count, char** arguments) { return run(cases, count, arguments); }\n")
        found = findings({"probe_tests.cpp": text})
        self.assertEqual(len(found), 1)
        self.assertIn("case_one", found[0])

    def test_an_unused_header_helper_is_not_a_root(self):
        files = {"probe_tests.cpp": '#include "helpers.hpp"\nint main() { return 0; }\n',
                 "helpers.hpp": "inline void start_workers() { TaskGroup group; }\n"}
        self.assertEqual(findings(files), [])

    def test_a_functor_is_reached_through_its_class(self):
        text = ("struct InChild final {\n"
                "    int operator()(int prefix) const { std::thread t([] {}); t.join(); return prefix; }\n"
                "};\n"
                "int explore(InChild run) { return run(1); }\n"
                "int main() { return explore(InChild{}); }\n")
        found = findings({"probe_tests.cpp": text})
        self.assertEqual(len(found), 1)
        self.assertIn("main -> InChild", found[0])

    def test_a_timeout_through_a_helper_and_a_named_time(self):
        text = ("constexpr Duration quiet_limit = Duration::milliseconds(30);\n"
                "void wait_quietly(WakeChannel& channel) { channel.wait(View<i64>(), quiet_limit); }\n"
                "void phase() { WakeChannel channel; wait_quietly(channel); }\n"
                "int main() { phase(); return 0; }\n")
        found = findings({"probe_tests.cpp": text})
        self.assertEqual(len(found), 1)
        self.assertIn("main -> phase -> wait_quietly", found[0])

    def test_each_undeclared_case_of_main_is_named(self):
        text = ("void one() { TaskGroup group; }\n"
                "void two() { word.wait_for(5, d); }\n"
                "int main() { one(); two(); return 0; }\n")
        found = findings({"probe_tests.cpp": text})
        self.assertEqual(len(found), 2)

    def test_a_namespace_scope_using_is_no_need(self):
        self.assertEqual(findings({"probe_tests.cpp": "using stxlib::TaskGroup;\nint main() { return 0; }\n"}), [])


class Registrations(unittest.TestCase):
    def test_only_registered_enabled_programs_are_read(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            programs = root / "programs.txt"
            lines = []
            for name in ("run", "unregistered", "disabled", "wrapped"):
                lines.append("%s\t%s\t%s|\n" % (name, root / (name + ".js"), root / (name + "_tests.cpp")))
            programs.write_text("".join(lines), encoding="utf-8")
            listing = {"tests": [
                {"name": "run", "command": ["/usr/bin/node", str(root / "run.js")]},
                {"name": "disabled", "command": [str(root / "disabled.js")],
                 "properties": [{"name": "DISABLED", "value": True}]},
                {"name": "wrapped", "command": ["python3", "-I", "compare.py", "--run", str(root / "wrapped.js")]},
            ]}
            ctest = root / "ctest.py"
            ctest.write_text("import sys\nsys.stdout.write(%r)\n" % json.dumps(listing), encoding="utf-8")
            selected = check_thread_needs.registered_programs(str(programs), [sys.executable, str(ctest)], directory)
            self.assertEqual([target for target, _ in selected], ["run", "wrapped"])

    def test_the_negative_control_is_caught(self):
        probe = Path(__file__).resolve().parent / "thread_needs_probe.cpp"
        self.assertEqual(check_thread_needs.main(["--expect-violation", "--source", str(probe)]), 0)
        self.assertEqual(check_thread_needs.main(["--source", str(probe)]), 1)

    def test_a_marked_form_must_be_caught(self):
        with tempfile.TemporaryDirectory() as directory:
            probe = Path(directory) / "probe_tests.cpp"
            probe.write_text("// thread-needs: expected timed-call\n"
                             "void phase() { TaskGroup group; }\nint main() { phase(); return 0; }\n",
                             encoding="utf-8")
            self.assertEqual(check_thread_needs.main(["--expect-violation", "--source", str(probe)]), 1)


if __name__ == "__main__":
    unittest.main()
