"""The SDK's order-dependent directives, written by construction (projects
desks/coordinator/queue/macos-census-rules.md, as ruled 2026-12-24).

Every item a fragment holds (an include, a macro definition, a declaration's line) stands under
the SDK's own directives around it, folded for its variant:
- a term that reads alike in every order is evaluated and folded away, never written (F1, F5):
  our configuration, compiler tests and __has_include (Q2), the header's own earlier definitions
  at fixed places, and every macro all the readings (the umbrella's and each public header's own
  listing) have in the same state by the line (undefined in all, as Q6 has it, or defined to its
  one body in all, which is expanded and evaluated, function-like macros and `##` included);
- only a macro whose state differs between the readings remains, and only under `defined`: a
  single `#ifdef M` / `#ifndef M` as is (F2, F3, F4b), anything else as one `#if` (F4c). One read
  as a value, or a term the folding cannot read, is a folding fault: a case, which fails the run;
- every macro a written condition names is defined by its holders' fragments at their SDK lines,
  in our form (fragments.macro_text): a header's guard by its fragment's guard, any other at its
  SDK line under its own conditions.

Also from the text: the SDK's indirect-only headers (`#ifndef __DISPATCH_INDIRECT__` / `#error`,
F4) and the `#define __need_X` selections before an include of clang's headers (F11d).

fragments.Graph holds the result: conditions, defined_at, guards, own, indirect, selections, cases.
"""

import bisect
import re
from typing import Callable, Iterable, Optional

import census
import fragments
import model as model_module

SINGLE = re.compile(r'^(!)?\(?\s*defined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\)?$')
DEFINED_TEST = re.compile(r'\bdefined\s*(?:\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)|([A-Za-z_][A-Za-z0-9_]*))')


PP_TOKEN = re.compile(r'\s*(?:(\.?\d(?:[A-Za-z0-9_.]|[eEpP][+-])*)|([A-Za-z_][A-Za-z0-9_]*)|'
                      r'(##|#|&&|\|\||==|!=|<=|>=|<<|>>|[-+*/%<>!~&|^()?:,]))')
NUMBER = re.compile(r'^(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)[uUlL]*$')


class Folder:
    """One variant's reading of the SDK's directives: which terms read alike in every order, and
    their values.

    A macro's state at a line of a header is fixed when our configuration sets it (F1), when the
    header's own definitions before the line stand under fixed conditions (F5), or when every
    reading that enters the header (the umbrella's and each public header's own listing) enters it
    with the macro in the same state: undefined in all, or defined, to its one body, in all. A
    fixed macro's value is its body, expanded (function-like macros with their arguments, `##`
    included) and evaluated. Only a macro whose state differs between the readings remains, and
    only under `defined`: a value that remains is a folding fault (Fault)."""

    def __init__(self, graph: fragments.Graph, texts: dict, predefined: set, values: dict,
                 listings: Iterable = ()) -> None:
        self.graph = graph
        self.texts = texts
        self.predefined = predefined
        includes = {file: set(found) for file, found in graph.includes.items()}
        defines = {file: {line for line, _, _ in found} for file, found in graph.defines.items()}
        self.index = census.Index(texts, predefined, includes, defines)
        self.index.set_values({'': values}, [''])
        self.values = values
        self.notes: list[str] = []
        self.listings = [listing for listing in listings if listing is not None] + list(graph.listings.values())
        # {macro: {body hash}} and the macros any reading undefines.
        self.digests: dict[str, set] = {}
        self.undone: set = set()
        for listing in self.listings:
            for found in listing.defines.values():
                for _, name, digest in found:
                    self.digests.setdefault(name, set()).add(digest)
            for found in listing.undefs.values():
                self.undone |= {name for _, name in found}
        for found in graph.defines.values():
            for _, name, digest in found:
                self.digests.setdefault(name, set()).add(digest)
        self.cache: dict[tuple, object] = {}
        self.points: dict[tuple, tuple] = {}

    # --- a macro's state -------------------------------------------------------------------------
    def state(self, name: str, file: str, line: int):
        """None (undefined in every order), (parameters, body) (defined alike in every order), or
        DEPENDENT."""
        key = (name, file, line)
        if key not in self.cache:
            self.cache[key] = self.find_state(name, file, line)
        return self.cache[key]

    def find_state(self, name: str, file: str, line: int):
        if name in self.predefined or census.CONFIG_PATTERN.match(name):
            value = self.values.get(name)
            return None if value is None else ('', value)
        text = self.texts.get(file)
        # The header's own definitions and undefinitions before the line.
        events = [(at, 'define', digest) for at, macro, digest in self.graph.defines.get(file, []) if macro == name]
        events += [(at, 'undef', None) for at, macro in self.graph.undefs.get(file, []) if macro == name]
        if text is not None:
            events += [(at, 'define', None) for at, macro, _ in text.defines if macro == name and
                       not any(event[0] == at for event in events)]
        events = sorted(event for event in events if event[0] < line)
        if events:
            if text is None or not all(self.index.path_fixed(text, at) for at, _, _ in events):
                return DEPENDENT
            at, kind, digest = events[-1]
            if kind == 'undef':
                return None
            if digest is None:
                return DEPENDENT  # a definition this variant's readings do not show
            return self.graph.bodies.get(digest, ('', ''))
        # As every reading has it by the line: defined before the last point of the run known to
        # precede the line (the header's entry, its earlier lines, the ends of its earlier includes).
        states = set()
        entered = False
        for number, listing in enumerate(self.listings):
            if file not in listing.enter_seq:
                continue
            entered = True
            first = listing.define_seq.get(name)
            states.add(first is not None and first < self.point(number, file, line))
        if not entered:
            return DEPENDENT
        if states == {False}:
            return None
        if states == {True} and name not in self.undone and len(self.digests.get(name, ())) == 1:
            digest = next(iter(self.digests[name]))
            for listing in self.listings:
                if digest in listing.bodies:
                    return listing.bodies[digest]
            return self.graph.bodies.get(digest, DEPENDENT)
        return DEPENDENT

    def point(self, number: int, file: str, line: int) -> int:
        """The last place in one reading known to come before `line` of `file`: its entry, its
        earlier lines, the ends of its earlier includes."""
        key = (number, file)
        if key not in self.points:
            listing = self.listings[number]
            marks = [(at, sequence) for at, sequence in listing.line_seq.get(file, {}).items()]
            marks += [(include[0], listing.leave_seq[include[3]]) for include in listing.includes.get(file, [])
                      if include[3] and include[3] in listing.leave_seq]
            marks.sort()
            running, best = [], listing.enter_seq[file]
            for at, sequence in marks:
                best = max(best, sequence)
                running.append(best)
            self.points[key] = ([at for at, _ in marks], running, listing.enter_seq[file])
        lines, running, entry = self.points[key]
        index = bisect.bisect_left(lines, line)
        return running[index - 1] if index else entry

    # --- expansion and evaluation ----------------------------------------------------------------
    def tokens(self, expression: str) -> list:
        """The preprocessing tokens of a condition or a body, each compiler test and __has_include
        replaced by the pinned compiler's answer (Q2)."""
        found, position = [], 0
        expression = re.sub(r'/\*.*?\*/|//.*$', ' ', expression)

        def test(match) -> str:
            key = re.sub(r'\s+', '', match.group(0))
            value = self.values.get(key)
            if value is None or not re.fullmatch(r'\d+', value):
                raise Fault('%s: the compiler gave no answer' % key)
            return ' %s ' % value

        expression = census.HAS_INCLUDE.sub(test, census.COMPILER_TESTS.sub(test, expression))
        while expression[position:].strip():
            match = PP_TOKEN.match(expression, position)
            if not match:
                raise Fault('a token this generator does not read: %r' % expression[position:position + 12])
            position = match.end()
            found.append(match.group(1) or match.group(2) or match.group(3))
        return found

    def expand(self, tokens: list, file: str, line: int, depth: int, hidden: frozenset) -> list:
        """The tokens with every fixed macro expanded and every `defined` and compiler test read:
        numbers, operators, and ('defined', M) for a macro whose state differs between orders."""
        if depth > 24:
            raise Fault('macros nested more than 24 deep')
        out, index = [], 0
        while index < len(tokens):
            token = tokens[index]
            if isinstance(token, (int, tuple)):
                out.append(token)
                index += 1
                continue
            if token == 'defined':
                if index + 1 < len(tokens) and tokens[index + 1] == '(':
                    name, index = tokens[index + 2], index + 4
                else:
                    name, index = tokens[index + 1], index + 2
                if census.ALWAYS_DEFINED.match(name):
                    out.append(1)
                    continue
                found = self.state(name, file, line)
                out.append(('defined', name) if found is DEPENDENT else int(found is not None))
                continue
            if re.match(r'^[A-Za-z_]', token):
                if census.ALWAYS_DEFINED.match(token):
                    raise Fault('%s: a compiler test this generator does not read' % token)
                if token in hidden:
                    out.append(0)
                    index += 1
                    continue
                found = self.state(token, file, line)
                if found is DEPENDENT:
                    raise Fault('%s is read as a value, and its definition differs between orders' % token)
                if found is None:
                    out.append(0)
                    index += 1
                    continue
                parameters, body = found
                if parameters:
                    if index + 1 >= len(tokens) or tokens[index + 1] != '(':
                        out.append(0)
                        index += 1
                        continue
                    close = self.closing(tokens, index + 1)
                    arguments = self.arguments(tokens[index + 2:close])
                    names = [item.strip() for item in parameters.strip('()').split(',') if item.strip()]
                    if len(names) != len(arguments) and not (not names and arguments == [[]]):
                        raise Fault('%s takes %d arguments, given %d' % (token, len(names), len(arguments)))
                    replaced = self.substitute(self.tokens(body), dict(zip(names, arguments)))
                    out += self.expand(replaced, file, line, depth + 1, hidden | {token})
                    index = close + 1
                    continue
                out += self.expand(self.tokens(body), file, line, depth + 1, hidden | {token})
                index += 1
                continue
            if re.match(r'^\.?\d', token):
                number = NUMBER.match(token)
                if not number:
                    raise Fault('%s is no integer' % token)
                digits = number.group(1)
                out.append(int(digits, 16) if digits[1:2] in ('x', 'X') else
                           int(digits, 8) if digits.startswith('0') and len(digits) > 1 else int(digits))
                index += 1
                continue
            if token in ('#', '##'):
                raise Fault('`%s` outside a macro body' % token)
            out.append(token)
            index += 1
        return out

    @staticmethod
    def closing(tokens: list, start: int) -> int:
        depth = 0
        for index in range(start, len(tokens)):
            if tokens[index] == '(':
                depth += 1
            elif tokens[index] == ')':
                depth -= 1
                if depth == 0:
                    return index
        raise Fault('unbalanced parentheses')

    @staticmethod
    def arguments(tokens: list) -> list:
        found, current, depth = [], [], 0
        for token in tokens:
            if token == ',' and depth == 0:
                found.append(current)
                current = []
                continue
            depth += token == '('
            depth -= token == ')'
            current.append(token)
        found.append(current)
        return found

    def substitute(self, body: list, arguments: dict) -> list:
        """A function-like macro's body with its arguments in place; `##` pastes its neighbours."""
        out: list = []
        index = 0
        while index < len(body):
            token = body[index]
            if token == '#':
                raise Fault('stringizing in a condition')
            if token == '##' and out and index + 1 < len(body):
                right = body[index + 1]
                right = arguments.get(right, [right])
                left = out.pop()
                pasted = self.tokens(str(left) + (str(right[0]) if right else ''))
                out += pasted + list(right[1:])
                index += 2
                continue
            if token in arguments:
                out += arguments[token]
            else:
                out.append(token)
            index += 1
        return out

    def fold(self, expression: str, kind: str, file: str, line: int) -> tuple:
        """(True, truth) for a directive that reads alike in every order, or (False, its text with
        every fixed term replaced by its value, and the macros it still tests)."""
        if kind in ('ifdef', 'ifndef', 'elifdef', 'elifndef'):
            expression = 'defined(%s)' % expression.strip()
            if kind in ('ifndef', 'elifndef'):
                expression = '!' + expression
        tokens = self.expand(self.tokens(expression), file, line, 0, frozenset())
        names = sorted({token[1] for token in tokens if isinstance(token, tuple)})
        if len(names) > 6:
            raise Fault('more than six order-dependent macros in one condition')
        results = set()
        for bits in range(1 << len(names)):
            assignment = {name: (bits >> index) & 1 for index, name in enumerate(names)}
            try:
                results.add(bool(census.evaluate([assignment[token[1]] if isinstance(token, tuple) else token
                                                  for token in tokens])))
            except census.Unknown as error:
                raise Fault('the expression does not evaluate (%s)' % error)
        if len(results) == 1:
            return True, results.pop(), set()
        text = ' '.join('defined(%s)' % token[1] if isinstance(token, tuple) else str(token) for token in tokens)
        return False, text, set(names)

    def condition(self, file: str, line: int, skip: str = '') -> tuple:
        """(condition or None, names it tests, whether the reading can hold the line at all, fault).
        `skip`: a macro of ours whose own `#ifndef` around its definition is left out (our macro's
        block writes it, where the definitions differ: Run.macro_site_texts)."""
        text = self.texts.get(file)
        if text is None:
            return None, set(), True, ''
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
            single = SINGLE.match(' '.join(expression.split()))
            if skip and must and ((kind in ('ifndef', 'elifndef') and expression.strip() == skip) or
                                  (kind in ('if', 'elif') and single and single.group(2) == skip and single.group(1))):
                continue
            try:
                fixed, value, found = self.fold(expression, kind, file, at)
            except Fault as fault:
                return None, set(), True, '#%s %s at line %d of %s: %s' % (
                    kind, ' '.join(expression.split()), at, fragments.label(file), fault)
            if fixed:
                if value != must:
                    return None, set(), False, ''
                continue
            names |= found
            clauses.append(value if must else '!(%s)' % value)
        if not clauses:
            return None, names, True, ''
        if len(clauses) == 1:
            single = SINGLE.match(clauses[0].replace('!(defined(', '!defined(').replace('))', ')').replace('! ', '!'))
            if single:
                return ('ifndef' if single.group(1) else 'ifdef', single.group(2)), names, True, ''
        return ('if', ' && '.join(clause if len(clauses) == 1 else '(%s)' % clause for clause in clauses)), names, True, ''


class Fault(Exception):
    """A condition the folding cannot read: a folding fault, never a condition to write."""


DEPENDENT = object()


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
              site_lines: set, listings: Iterable = ()) -> list:
    """Writes every item's condition by construction into graph.conditions; the definitions its
    conditions need into graph.defined_at and graph.guards; the indirect-only headers into
    graph.indirect; the __need_ selections into graph.selections. Returns the report's lines: a
    condition on a macro no SDK header of this variant defines (Q5), a term not folded."""
    written = set(written)
    files = [file for file in graph.includes if model_module.header_name(file) or fragments.resource_name(file)]
    texts = {}
    unreadable: list[str] = []
    for file in files:
        try:
            texts[file] = census.HeaderText(file, source(file))
        except OSError:
            unreadable.append('header %s: its text is unreadable' % fragments.label(file))
    folder = Folder(graph, texts, predefined, values, listings)
    notes = folder.notes + unreadable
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
    faults: set = set()

    def settle(file: str, item: tuple) -> set:
        line = item[1] if item[0] == 'line' else item[1][0]
        skip = item[1][1] if item[0] == 'define' and item[1][1] in written else ''
        if (file, line, skip) not in by_line:
            by_line[(file, line, skip)] = folder.condition(file, line, skip)
            fault = by_line[(file, line, skip)][3]
            if fault and fault not in faults:
                # A folding fault: never a condition to write; the run fails on it (a case).
                faults.add(fault)
                graph.cases.append('folding fault: %s' % fault)
        condition, names, _, _ = by_line[(file, line, skip)]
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
    # An include guard our sources name (`#ifdef _SYS_PARAM_H_`): the fragment's guard defines it
    # under the SDK's name (Q9 class h).
    for file in sdk:
        guard = texts[file].guard
        if guard and guard[2] in written:
            graph.guards[file] = guard[2]
    # The holders of every macro a written condition names, to a fixpoint (a holder's own definition
    # may stand under conditions on more macros).
    done: set = set()
    while needed - done:
        macro = sorted(needed - done)[0]
        done.add(macro)
        if macro in graph.guards.values():
            continue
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
