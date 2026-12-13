#!/usr/bin/env python3
"""tools/check_lifetimebound.py's own tests (the lifetimebound gate, roadmap
item 12): which declarations return a borrow of an argument, the three ways
one passes, and what is not a declaration."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))

import check_lifetimebound  # noqa: E402


def names(text):
    return [finding.name for finding in check_lifetimebound.check_text("x.hpp", text)]


class Findings(unittest.TestCase):
    def test_view_returned_from_a_reference_parameter(self):
        self.assertEqual(names("std::string_view name_of(const Item& item);"), ["name_of"])
        self.assertEqual(names("[[nodiscard]] std::span<const int> rows(const Table& table) noexcept;"), ["rows"])
        self.assertEqual(names("TextView trim(const TextView text) noexcept;"), ["trim"])
        self.assertEqual(names("inline View<char> fill(MutableView<char> room, usize n) {\n return room; }"), ["fill"])
        self.assertEqual(names("BorrowedText label(Control& control);"), ["label"])

    def test_multi_line_declaration_and_template(self):
        text = ("template <typename T>\n[[nodiscard]] std::span<const T>\n"
                "    as_span(const stxlib::Vector<T>& values,\n            std::size_t first);\n")
        self.assertEqual(names(text), ["as_span"])

    def test_class_members_with_parameters(self):
        text = "class Store final {\npublic:\n    std::string_view text(const Key& key) const& noexcept;\n};\n"
        self.assertEqual(names(text), ["text"])
        aligned = "struct alignas(64) Row final {\n    std::string_view cell(const Key& key) const;\n};\n"
        self.assertEqual(names(aligned), ["cell"])


class Passes(unittest.TestCase):
    def test_annotated_parameter(self):
        self.assertEqual(names("std::string_view name_of(const Item& item GUI_FORMS_LIFETIMEBOUND);"), [])
        self.assertEqual(names("TextView trim(const TextView text STXLIB_LIFETIMEBOUND) noexcept;"), [])
        self.assertEqual(names("std::string_view f(const A& a [[clang::lifetimebound]], int b);"), [])

    def test_deleted_rvalue_overload(self):
        text = ("std::span<const Row> rows(const Table& table);\n"
                "std::span<const Row> rows(const Table&& table) = delete;\n")
        self.assertEqual(names(text), [])

    def test_deleted_rvalue_object(self):
        text = ("class S {\n    TextView text(TextView key) const& noexcept;\n"
                "    TextView text(TextView key) const&& = delete;\n};\n")
        self.assertEqual(names(text), [])

    def test_annotated_object(self):
        self.assertEqual(names("struct S {\n    TextView value(TextView key) const noexcept STXLIB_LIFETIMEBOUND;\n};"), [])

    def test_exemption_comment(self):
        text = "// lifetimebound: none, the kind's static name\nstd::string_view kind_name(const Node& node);\n"
        self.assertEqual(names(text), [])
        self.assertEqual(names("std::string_view kind_name(const Node& node); // lifetimebound: none, static"), [])

    def test_nothing_to_borrow(self):
        self.assertEqual(names("std::string_view kind_name(Kind kind) noexcept;"), [])
        self.assertEqual(names("std::string_view at(const std::size_t& index);"), [])
        self.assertEqual(names("TextView pool_text(const u16 position) noexcept;"), [])
        self.assertEqual(names("std::string_view view_of(const char* bytes, std::size_t count);"), [])
        self.assertEqual(names("std::string_view take(std::string&& text) = delete;"), [])


class NotDeclarations(unittest.TestCase):
    def test_locals_inside_bodies(self):
        text = "void f(const Item& item) {\n    const std::string_view name(item.name);\n    use(name);\n}\n"
        self.assertEqual(names(text), [])

    def test_out_of_line_member_definition(self):
        self.assertEqual(names("std::string_view Store::text(const Key& key) const {\n    return {};\n}\n"), [])

    def test_comments_and_literals(self):
        self.assertEqual(names("// std::string_view f(const A& a);\nconst char* t = \"std::string_view g(const A& a);\";"),
                         [])

    def test_namespace_scope_variable(self):
        self.assertEqual(names("namespace n {\nconstexpr std::string_view title(\"x\");\n}\n"), [])


if __name__ == "__main__":
    unittest.main()
