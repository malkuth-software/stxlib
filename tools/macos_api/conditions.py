"""The SDK's order-dependent directives, written by construction (projects
desks/coordinator/queue/macos-census-rules.md, as ruled 2026-12-24).

Every item a fragment holds (an include, a macro definition, a declaration's line) stands under
the SDK's own directives around it, folded for its variant:
- a term that reads alike in every order is evaluated and folded away, never written (F1, F5):
  our configuration, compiler tests and __has_include (Q2), the header's own earlier definitions
  at fixed places, and every macro all the readings (the umbrella's and each public header's own
  listing) have in the same state by the line (undefined in all, as Q6 has it, or defined to its
  one body in all, which is expanded and evaluated, function-like macros and `##` included);
- only a macro whose state differs between the readings remains: under `defined`, a single
  `#ifdef M` / `#ifndef M` as is (F2, F3, F4b), anything else as one `#if` (F4c); read as a value
  (ruled 2026-12-25), the term as the SDK writes it, a call with its arguments as they stand;
- every macro a written condition names is defined by its holders' fragments at their SDK lines,
  under their own folded conditions: a header's guard by its fragment's guard, one of clang's
  headers by itself, any other in our form (fragments.macro_text). For a macro read as a value
  that form is its definition's normalized tokens, and every macro its body reads is held the same
  way, so the preprocessor reads our tree as it reads the SDK, in every order. A definition with
  no form of ours, or a term the folding cannot read, is a folding fault: a case, which fails the
  run. A definition in the text that no reading takes is no event (zconf.h's MAXSEG_64K).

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
        # The macros a condition reads as a value whose state differs between orders.
        self.value_read: set = set()

    def compiler_test(self, name: str) -> bool:
        """A name of the compiler's tests that no SDK header defines in any reading (`__has_ptrcheck`
        is cdefs.h's own `#define __has_ptrcheck 0` where the compiler has none)."""
        return bool(census.ALWAYS_DEFINED.match(name)) and name not in self.digests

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
        # A definition in the text that no reading of the variant takes (zconf.h's `#define
        # MAXSEG_64K` under SYS16BIT) is taken in no order the readings cover: it is no event.
        events = sorted(event for event in events if event[0] < line)
        if events:
            if text is None or not all(self.index.path_fixed(text, at) for at, _, _ in events):
                return DEPENDENT
            at, kind, digest = events[-1]
            if kind == 'undef':
                return None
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

        def later(match) -> str:
            # A compiler test whose operand may be a parameter (`__has_attribute(attribute)` in
            # CGBase.h's wrapper) is read in expand, after its macro's arguments are in place.
            key = re.sub(r'\s+', '', match.group(0))
            value = self.values.get(key)
            return ' %s ' % value if value is not None and re.fullmatch(r'\d+', value) else match.group(0)

        expression = census.HAS_INCLUDE.sub(test, census.COMPILER_TESTS.sub(later, expression))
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
                if self.compiler_test(name):
                    out.append(1)
                    continue
                found = self.state(name, file, line)
                out.append(('defined', name) if found is DEPENDENT else int(found is not None))
                continue
            if re.match(r'^[A-Za-z_]', token) and index + 1 < len(tokens) and tokens[index + 1] == '(' and \
                    census.COMPILER_TESTS.match(token + '(x)'):
                # A compiler test, its operand as the arguments put it: the pinned compiler's answer.
                close = self.closing(tokens, index + 1)
                key = token + '(' + ''.join(str(item) for item in tokens[index + 2:close]) + ')'
                value = self.values.get(key)
                if value is None or not re.fullmatch(r'\d+', value):
                    raise Fault('%s: the compiler gave no answer' % key)
                out.append(int(value))
                index = close + 1
                continue
            if re.match(r'^[A-Za-z_]', token):
                if self.compiler_test(token):
                    value = self.values.get(token)
                    if value is None or not re.fullmatch(r'\d+', value):
                        raise Fault('%s: a compiler test this generator does not read' % token)
                    out.append(int(value))
                    index += 1
                    continue
                if token in hidden:
                    out.append(0)
                    index += 1
                    continue
                found = self.state(token, file, line)
                if found is DEPENDENT:
                    # Read as a value where its definition differs between orders: the term is
                    # written as the SDK writes it (a call with its arguments as they stand), and
                    # every definition of the macro is written in our form (construct).
                    end = index + 1
                    if end < len(tokens) and tokens[end] == '(' and self.function_like(token):
                        end = self.closing(tokens, end) + 1
                    out.append(('value', token, ' '.join(str(item) for item in tokens[index:end])))
                    self.value_read.add(token)
                    index = end
                    continue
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

    def function_like(self, name: str) -> bool:
        return any(self.bodies_of(digest)[0].strip() for digest in self.digests.get(name, ()))

    def bodies_of(self, digest: str) -> tuple:
        for listing in self.listings:
            if digest in listing.bodies:
                return listing.bodies[digest]
        return self.graph.bodies.get(digest, ('', ''))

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
        if any(isinstance(token, tuple) and token[0] == 'value' for token in tokens):
            # A term read as a value stays as the SDK writes it: the compiler decides it.
            text = ' '.join(token[2] if isinstance(token, tuple) and token[0] == 'value' else
                            'defined(%s)' % token[1] if isinstance(token, tuple) else str(token) for token in tokens)
            return False, text, {token[1] for token in tokens if isinstance(token, tuple)}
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

    def condition(self, file: str, line: int, skip: str = '', kept: str = '') -> tuple:
        """(condition or None, names it tests, whether the reading can hold the line at all, fault).
        `skip`: a macro of ours whose own `#ifndef` around its definition is left out (our macro's
        block writes it, where the definitions differ: Run.macro_site_texts). `kept`: the include
        guard of an include's target (Graph.text_guarded): its `#ifndef` around the include is
        written as the SDK writes it, never folded (every reading has read the target first, and a
        unit that includes the fragment alone has not)."""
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
            if kept and must and ((kind in ('ifndef', 'elifndef') and expression.strip() == kept) or
                                  (kind in ('if', 'elif') and single and single.group(2) == kept and single.group(1))):
                names.add(kept)
                clauses.append('!defined(%s)' % kept)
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


def value_names(definition: tuple, folder: Folder) -> set:
    """The SDK macros a definition's body reads (not its parameters, the compiler's tests, nor our
    configuration): each is read as a value where the definition is."""
    import expansion
    parameters = set(expansion.parameters_of(definition[0])) if definition[0].strip() else set()
    try:
        items = expansion.tokens(definition[1])
    except expansion.Failure as failure:
        raise Fault(str(failure))
    if '#' in items:
        raise Fault('stringizing')
    return {item for item in items if re.match(r'^[A-Za-z_]', item) and item not in parameters and
            item in folder.digests and not folder.compiler_test(item) and item not in folder.predefined}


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


def unread_includes(graph: fragments.Graph, texts: dict, source: Callable) -> tuple:
    """The includes an SDK header writes that no reading shows, because every reading had read
    their target before it: the directive does nothing then (the target's include guard, or the
    `#ifndef` of that guard around the include, skips it), and no -E listing records it. It is
    part of the header all the same, and a unit that includes the header's fragment alone needs
    it: IOHIDBase.h's plain include of CoreFoundation.h, which every reading reaches after
    CoreFoundation; AEDataModel.h's `#ifndef __CARBONCORE__` / `#include <CarbonCore/CarbonCore.h>`.
    Read from the header's own text; the target is the file the same spelling resolves to
    (Graph.resolve), and it must be read in this variant. An include under the `#ifndef` of its
    target's guard is recorded in graph.text_guarded, whose condition construct writes unfolded.
    Returns (notes for the report, [(file, line, target, spelling, kept guard, conditioned)])."""
    notes, found = [], []
    for file, text in texts.items():
        if not model_module.header_name(file):
            continue
        present = {line for line, _ in graph.includes.get(file, [])}
        for number, directive in text.directives:
            match = census.INCLUDE_DIRECTIVE.match(directive)
            if not match or match.group(1) in ('__include_macros', 'include_next') or number in present:
                continue
            spelled = re.match(r'([<"])([^>"]+)[>"]', match.group(2).strip())
            if not spelled:
                continue
            angled = spelled.group(1) == '<'
            target = graph.resolve(spelled.group(2), angled, file, match.group(1), None)
            if not target or target == file or not model_module.header_name(target):
                continue
            around = text.around(number)
            kept = ''
            if around:
                condition = fragments.single_condition(around[-1], number)
                if condition is not None and condition[0] == 'ifndef':
                    try:
                        guard = texts[target].guard if target in texts else fragments.include_guard(source(target))
                    except OSError:
                        guard = None
                    if guard and guard[2] == condition[1]:
                        kept = condition[1]
            if target not in graph.includes:
                if kept:
                    notes.append('include of %s at line %d of %s under `#ifndef %s`: its target is in no reading of '
                                 'this variant' % (fragments.label(target), number, fragments.label(file), kept))
                continue
            # Under conditions other than that guard: written only where a reading can hold the line.
            conditioned = len(around) > (1 if kept else 0)
            found.append((file, number, target, (spelled.group(2), angled, match.group(1)), kept, conditioned))
    return notes, found


def add_include(graph: fragments.Graph, file: str, number: int, target: str, spelling: tuple, kept: str) -> None:
    graph.includes[file] = sorted(graph.includes.get(file, []) + [(number, target)])
    graph.spellings.setdefault((file, number), spelling)
    if kept:
        graph.text_guarded[(file, 'include', (number, target))] = kept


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
    notes, unread = unread_includes(graph, texts, source)
    unreadable += notes
    trial = Folder(graph, texts, predefined, values, listings) if any(entry[5] for entry in unread) else None
    for file, number, target, spelling, kept, conditioned in unread:
        if conditioned:
            # Its other conditions: never where they fold false (or cannot be read) in this variant.
            _, _, holdable, fault = trial.condition(file, number, '', kept)
            if not holdable or fault:
                continue
        add_include(graph, file, number, target, spelling, kept)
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
        kept = graph.text_guarded.get((file,) + item, '')
        if (file, line, skip, kept) not in by_line:
            by_line[(file, line, skip, kept)] = folder.condition(file, line, skip, kept)
            fault = by_line[(file, line, skip, kept)][3]
            if fault and fault not in faults:
                # A folding fault: never a condition to write; the run fails on it (a case).
                faults.add(fault)
                graph.cases.append('folding fault: %s' % fault)
        condition, names, _, _ = by_line[(file, line, skip, kept)]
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
            else:
                # A written macro (roots.txt's, or a FORMS form such as MIN) is ours at every SDK
                # site, whatever item its condition stands on: Foundation's `#if !defined(MIN)`
                # around `#define __NSMIN_IMPL__`, a definition not ours, names MIN, and our MIN
                # block holds it (graph.own).
                needed |= names & written
    # An include guard our sources name (`#ifdef _SYS_PARAM_H_`): the fragment's guard defines it
    # under the SDK's name (Q9 class h).
    for file in sdk:
        guard = texts[file].guard
        if guard and guard[2] in written:
            graph.guards[file] = guard[2]
    # The holders of every macro a written condition names, to a fixpoint (a holder's own definition
    # may stand under conditions on more macros).
    done: set = set()
    # Every one of clang's headers that defines anything: a leaf such as __stddef_null.h includes
    # nothing, so it is no key of graph.includes.
    resources = sorted({file for file in list(graph.defines) + files if fragments.resource_name(file)})
    while needed - done:
        macro = sorted(needed - done)[0]
        done.add(macro)
        if macro in graph.guards.values():
            continue
        if macro in written:
            graph.own.add(macro)
            continue
        holders = 0
        # A definition in one of clang's headers is its holder (NULL in stddef.h).
        if any(name == macro for file in resources for _, name, _ in graph.defines.get(file, [])):
            graph.resource_held.add(macro)
            holders += 1
        for file in sdk:
            text = texts[file]
            if text.guard and text.guard[2] == macro:
                graph.guards[file] = macro
                holders += 1
                continue
            for at, name, digest in graph.defines.get(file, []):
                if name != macro:
                    continue
                holders += 1
                entries = graph.defined_at.setdefault(file, [])
                if (at, macro) not in entries:
                    entries.append((at, macro))
                    entries.sort()
                needed |= settle(file, ('define', (at, macro)))
                if macro in folder.value_read:
                    # Its definition is written in our form, so the macros its body reads are
                    # read as values too, and written at their sites in turn.
                    body = folder.bodies_of(digest)
                    try:
                        read = value_names(body, folder)
                    except Fault as fault:
                        case = 'folding fault: %s at line %d of %s has no form of ours (%s)' % (
                            macro, at, fragments.label(file), fault)
                        if case not in graph.cases:
                            graph.cases.append(case)
                        continue
                    folder.value_read |= read
                    needed |= read
        if not holders:
            notes.append('condition on %s: no SDK header this variant reads defines it' % macro)
    graph.value_read |= folder.value_read
    # The cases an observed difference raised that a written condition now decides are settled.
    graph.cases = [case for file, item, case in graph.pending if graph.conditions.get((file,) + item) is None] + \
        [case for case in graph.cases]
    graph.pending = []
    return notes
