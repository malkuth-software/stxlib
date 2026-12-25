"""The SDK's order-dependent directives, written by construction (projects
desks/coordinator/queue/macos-census-rules.md, as ruled 2026-12-24).

Every item a fragment holds (an include, a macro definition, a declaration's line) stands under
the SDK's own directives around it, folded for its variant:
- terms that read alike in every order (our configuration, compiler tests, __has_include, macros
  no header defines (Q6), macros the header's own includes always define, the header's own earlier
  definitions at fixed places) become their values (F1, F5);
- what remains (another header's guard, a once-macro, a macro other headers define) is written:
  a single `#ifdef M` / `#ifndef M` as is (F2, F3, F4b), anything else as one `#if` of the folded
  terms (F4c);
- every macro a written condition names is defined by its holders' fragments at their SDK lines:
  a header's guard by its fragment's guard, any other at its SDK line under its own conditions.

Also from the text: the SDK's indirect-only headers (`#ifndef __DISPATCH_INDIRECT__` / `#error`,
F4) and the `#define __need_X` selections before an include of clang's headers (F11d).

The census's Index (census.py) reads the categories and the values; fragments.Graph holds the
result: conditions, defined_at, guards, own, indirect, selections, notes.
"""

import re
from typing import Callable, Iterable, Optional

import census
import fragments
import model as model_module

SINGLE = re.compile(r'^(!)?\(?\s*defined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\)?$')
DEFINED_TEST = re.compile(r'\bdefined\s*(?:\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)|([A-Za-z_][A-Za-z0-9_]*))')


class Folder:
    """One variant's reading of the SDK's directives: which terms are fixed, and their values."""

    def __init__(self, graph: fragments.Graph, texts: dict, predefined: set, values: dict) -> None:
        self.graph = graph
        self.texts = texts
        includes = {file: set(found) for file, found in graph.includes.items()}
        defines = {file: {line for line, _, _ in found} for file, found in graph.defines.items()}
        self.index = census.Index(texts, predefined, includes, defines)
        self.index.set_values({'': values}, [''])
        self.values = values
        self.notes: list[str] = []

    def dependent(self, name: str, text: census.HeaderText, line: int) -> bool:
        """Whether a macro's state at a line depends on the order headers are read in."""
        if census.ALWAYS_DEFINED.match(name):
            return False
        category = self.index.category(name, text.path, line)
        if category in ('config', 'self', 'undefined'):
            return False
        if category == 'same':
            return not all(self.index.path_fixed(text, at) for at, defined, _ in text.defines
                           if defined == name and at < line)
        return True

    def read_value(self, name: str, text: census.HeaderText, line: int, defined: bool):
        """A fixed macro's state at a line: None (undefined), 1 for `defined`, or its integer value."""
        category = self.index.category(name, text.path, line)
        if category == 'config':
            return self.index.lookup(name, None, None, '', {}, defined=defined)
        if category == 'undefined':
            return None
        if category == 'self':
            if defined:
                return 1
            options = [option for option in self.index.value_options(name, text, line) if option is not None]
            if len(options) == 1 and options[0] != census.DEFINED:
                return options[0]
            raise census.Unknown(name)
        # The header's own definition before the line, as this variant's reading has it.
        state = None
        events = [(at, 'define', digest) for at, macro, digest in self.graph.defines.get(text.path, []) if macro == name]
        events += [(at, 'undef', '') for at, macro in self.graph.undefs.get(text.path, []) if macro == name]
        for at, kind, digest in sorted(events):
            if at >= line:
                break
            state = digest if kind == 'define' else None
        if state is None:
            return None
        if defined:
            return 1
        body = self.graph.bodies.get(state, ('', ''))[1].strip()
        number = re.fullmatch(r'\(?\s*(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\s*\)?', body)
        if not number or self.graph.bodies.get(state, ('', ''))[0]:
            raise census.Unknown(name)
        return int(number.group(1), 0) if not number.group(1).startswith('0') or len(number.group(1)) == 1 \
            or number.group(1)[1] in 'xX' else int(number.group(1), 8)

    def fold(self, expression: str, kind: str, text: census.HeaderText, line: int) -> tuple:
        """(True, truth) for a directive fixed in every order, or (False, its text with every fixed
        term replaced by its value, and the names it still tests)."""
        if kind in ('ifdef', 'ifndef', 'elifdef', 'elifndef'):
            negate = kind in ('ifndef', 'elifndef')
            if self.dependent(expression, text, line):
                return False, ('!defined(%s)' if negate else 'defined(%s)') % expression, {expression}
            truth = self.read_value(expression, text, line, True) is not None
            return True, truth != negate, set()
        expression = re.sub(r'/\*.*?\*/|//.*$', ' ', expression)
        names: set = set()

        def defined(match) -> str:
            name = match.group(1) or match.group(2)
            if census.ALWAYS_DEFINED.match(name):
                return ' 1 '
            if self.dependent(name, text, line):
                names.add(name)
                return ' defined(%s) ' % name
            try:
                return ' %d ' % int(self.read_value(name, text, line, True) is not None)
            except census.Unknown:
                names.add(name)
                return ' defined(%s) ' % name

        expression = DEFINED_TEST.sub(defined, expression)

        def test(match) -> str:
            key = re.sub(r'\s+', '', match.group(0))
            value = self.values.get(key)
            return ' %s ' % value if value is not None and re.fullmatch(r'\d+', value) else match.group(0)

        expression = census.HAS_INCLUDE.sub(test, census.COMPILER_TESTS.sub(test, expression))

        def identifier(match) -> str:
            name = match.group(0)
            if name == 'defined' or census.ALWAYS_DEFINED.match(name):
                return name
            if self.dependent(name, text, line):
                names.add(name)
                return name
            try:
                value = self.read_value(name, text, line, False)
            except census.Unknown:
                # A value we cannot fold (a body that is no integer): written, and its holders define it.
                names.add(name)
                return name
            return '0' if value is None else str(value)

        # Identifiers outside `defined(...)`, which the first pass already wrote.
        parts = re.split(r'(defined\([A-Za-z_][A-Za-z0-9_]*\))', expression)
        expression = ''.join(part if part.startswith('defined(') else
                             re.sub(r'(?<![0-9A-Za-z_])[A-Za-z_][A-Za-z0-9_]*', identifier, part) for part in parts)
        expression = ' '.join(expression.split())
        if names or census.COMPILER_TESTS.search(expression) or census.HAS_INCLUDE.search(expression):
            return False, expression, names
        tokens = self.index.tokens(expression, None, None, '', {})
        return True, bool(census.evaluate(tokens)), set()

    def condition(self, file: str, line: int, skip: str = '') -> tuple:
        """(condition or None, names it tests, whether the reading can hold the line at all).
        `skip`: a macro of ours whose own `#ifndef` around its definition is left out (our macro's
        block writes it, where the definitions differ: Run.macro_site_texts)."""
        text = self.texts.get(file)
        if text is None:
            return None, set(), True
        clauses, names = [], set()
        # Each branch taken to reach the line, read at its own directive's line.
        path = []
        for block in text.around(line):
            branches = text.branches.get((block[0], block[1]), [(block[0], block[2], block[3])])
            taken = max(index for index, branch in enumerate(branches) if branch[0] < line)
            for index, (at, kind, expression) in enumerate(branches[:taken + 1]):
                if kind != 'else':
                    path.append((at, expression, kind, index == taken))
        for at, expression, kind, must in path:
            if skip and must and ((kind in ('ifndef', 'elifndef') and expression == skip) or
                                  (kind in ('if', 'elif') and SINGLE.match(' '.join(expression.split())) and
                                   SINGLE.match(' '.join(expression.split())).group(2) == skip and
                                   SINGLE.match(' '.join(expression.split())).group(1))):
                continue
            try:
                fixed, value, found = self.fold(expression, kind, text, at)
            except census.Unknown:
                self.notes.append('#%s %s at line %d of %s: a term this generator cannot fold, written as is'
                                  % (kind, census.names_of(expression), at, fragments.label(file)))
                fixed, value, found = False, ('defined(%s)' % expression if kind in ('ifdef', 'elifdef') else
                                              '!defined(%s)' % expression if kind in ('ifndef', 'elifndef') else
                                              ' '.join(expression.split())), \
                    set(model_module.IDENTIFIER.findall(expression)) - {'defined'}
            if fixed:
                if value != must:
                    return None, set(), False
                continue
            names |= found
            clauses.append(value if must else '!(%s)' % value)
        if not clauses:
            return None, names, True
        if len(clauses) == 1:
            single = SINGLE.match(clauses[0].replace('!(defined(', '!defined(').replace('))', ')'))
            if single:
                return ('ifndef' if single.group(1) else 'ifdef', single.group(2)), names, True
        return ('if', ' && '.join(clause if len(clauses) == 1 else '(%s)' % clause for clause in clauses)), names, True


def need_selections(text: census.HeaderText) -> dict:
    """{include line: [(define line, __need_ macro)]}: the selections the SDK makes before each
    include (`#define __need_size_t` then `#include <stddef.h>`); clang's header undefines them."""
    found, pending = {}, []
    for number, directive in text.directives:
        define = re.match(r'^#\s*define\s+(__need_[A-Za-z0-9_]+)', directive)
        if define:
            pending.append((number, define.group(1)))
            continue
        undo = re.match(r'^#\s*undef\s+(__need_[A-Za-z0-9_]+)', directive)
        if undo:
            pending = [item for item in pending if item[1] != undo.group(1)]
            continue
        if census.INCLUDE_DIRECTIVE.match(directive) and pending:
            found[number] = list(pending)
            pending = []
    return found


def construct(graph: fragments.Graph, source: Callable, predefined: set, values: dict, written: Iterable[str],
              site_lines: set) -> list:
    """Writes every item's condition by construction into graph.conditions; the definitions its
    conditions need into graph.defined_at and graph.guards; the indirect-only headers into
    graph.indirect; the __need_ selections into graph.selections. Returns the report's lines: a
    condition on a macro no SDK header of this variant defines (Q5), a term not folded."""
    written = set(written)
    files = [file for file in graph.includes if model_module.header_name(file) or fragments.resource_name(file)]
    texts = {}
    for file in files:
        try:
            texts[file] = census.HeaderText(file, source(file))
        except OSError:
            graph.notes.append('header %s: its text is unreadable' % fragments.label(file))
    folder = Folder(graph, texts, predefined, values)
    notes = folder.notes
    sdk = [file for file in files if model_module.header_name(file) and file in texts]
    lines_of: dict = {}
    for site_file, line in site_lines:
        lines_of.setdefault(site_file, set()).add(line)

    def items_of(file: str) -> list:
        found = [('include', (line, target)) for line, target in graph.includes.get(file, [])]
        found += [('define', (line, macro)) for line, macro, _ in graph.defines.get(file, [])]
        found += [('line', line) for line in sorted(lines_of.get(file, ()))]
        return found

    needed: set = set()
    by_line: dict = {}

    def settle(file: str, item: tuple) -> set:
        line = item[1] if item[0] == 'line' else item[1][0]
        skip = item[1][1] if item[0] == 'define' and item[1][1] in written else ''
        if (file, line, skip) not in by_line:
            by_line[(file, line, skip)] = folder.condition(file, line, skip)
        condition, names, _ = by_line[(file, line, skip)]
        if condition is None:
            graph.conditions.pop((file,) + item, None)
        else:
            graph.conditions[(file,) + item] = condition
        return names

    placed_defines = {(file, line, name) for name, entries in fragments.macro_sites(graph).items() if name in written
                      for file, line, _ in entries}
    for file in sdk:
        text = texts[file]
        # The __need_ selections before an include of clang's headers: written at their lines.
        selections = need_selections(text)
        for line, target in graph.includes.get(file, []):
            if fragments.resource_name(target) and line in selections:
                needs = frozenset(name for _, name in selections[line])
                graph.selections[(file, line)] = needs
                for at, name in selections[line]:
                    if any(entry[:2] == (at, name) for entry in graph.defines.get(file, [])):
                        entries = graph.defined_at.setdefault(file, [])
                        if (at, name) not in entries:
                            entries.append((at, name))
                            entries.sort()
        # The indirect-only header: its #error stands in our fragment as the SDK's directive.
        for number, directive in text.directives:
            if re.match(r'^#\s*error\b', directive):
                macro = census.indirect_only(text, number, folder.index)
                if macro:
                    graph.indirect[file] = macro
                    needed.add(macro)
        for item in items_of(file):
            names = settle(file, item)
            line = item[1] if item[0] == 'line' else item[1][0]
            placed = item[0] != 'define' or (file, line, item[1][1]) in placed_defines or \
                (line, item[1][1]) in graph.defined_at.get(file, [])
            if placed:
                needed |= names
    # The holders of every macro a written condition names, to a fixpoint (a holder's own definition
    # may stand under conditions on more macros).
    done: set = set()
    while needed - done:
        macro = sorted(needed - done)[0]
        done.add(macro)
        if macro in written:
            graph.own.add(macro)
            continue
        holders = 0
        for file in sdk:
            text = texts[file]
            if text.guard and text.guard[2] == macro:
                graph.guards[file] = macro
                holders += 1
                continue
            for at, name, _ in graph.defines.get(file, []):
                if name != macro:
                    continue
                holders += 1
                entries = graph.defined_at.setdefault(file, [])
                if (at, macro) not in entries:
                    entries.append((at, macro))
                    entries.sort()
                needed |= settle(file, ('define', (at, macro)))
        if not holders:
            notes.append('condition on %s: no SDK header this variant reads defines it' % macro)
    # The cases an observed difference raised that a written condition now decides are settled.
    graph.cases = [case for file, item, case in graph.pending if graph.conditions.get((file,) + item) is None] + \
        [case for case in graph.cases]
    graph.pending = []
    return notes
