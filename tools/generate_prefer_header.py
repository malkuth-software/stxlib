#!/usr/bin/env python3
"""Generates include/stxlib/prefer.hpp: STXlib's names first, std's after.

The owner's lookup rule (2026-12-13): in a program that writes
`using namespace std;` and uses STXlib, an unqualified name means STXlib's
whenever STXlib has that name, and std's only when STXlib does not. If
STXlib has a function name at all, only STXlib's overloads count.

The header holds one using-declaration per public name of namespace stxlib
(types, aliases, concepts, function objects, constants) and one namespace
alias per public nested namespace (stxlib::text becomes `text`). A
using-declaration declares the name in the scope that includes the header,
so it hides what `using namespace std;` makes visible from the global
namespace. Every public free function is a function object
(`struct f_t { ... }; inline constexpr f_t f{};`): ordinary lookup that finds
an object does no argument-dependent lookup, so std's overloads are never
candidates.

Members of nested namespaces stay qualified (`text::compare`): two nested
namespaces may hold the same name (xml::read and io::read), and bringing
both in would make each ambiguous.

Public means: declared in a header directly under include/stxlib/, in
namespace stxlib or a nested namespace other than `detail` or an anonymous
one. Names under a preprocessor condition without an #else (the bounded
XML build, for example) are emitted under the same condition.

Usage:
  python3 -I tools/generate_prefer_header.py [--root DIR]          write the header
  python3 -I tools/generate_prefer_header.py --check [--root DIR]  exit 1 when the
        header differs from what the sources give, or a public free function
        is not a function object
  python3 -I tools/generate_prefer_header.py --list-functions [--root DIR]
        print every public free function with its overload count

Standard library only. It reads sources; it compiles nothing.
"""

import argparse
import dataclasses
import pathlib
import re
import sys

GENERATED_NAME: str = 'prefer.hpp'

# Tokens: identifiers, numbers, the two-character punctuators the reader
# needs to tell apart, then any other single character.
TOKEN = re.compile(r'[A-Za-z_][A-Za-z0-9_]*|[0-9][A-Za-z0-9_.\']*|::|->|\.\.\.|\S')
CLASS_KEYS: frozenset[str] = frozenset({'struct', 'class', 'union'})
# Identifiers that may stand before a parenthesised group in a declaration
# without naming a function.
NOT_FUNCTION_NAMES: frozenset[str] = frozenset({
    'alignas', 'decltype', 'noexcept', 'requires', 'sizeof', 'alignof', '__attribute__', '__declspec',
    'static_assert', 'explicit', 'template', 'operator'})


@dataclasses.dataclass
class Token:
    text: str
    line: int
    condition: str  # the preprocessor condition the token sits under; '' for none
    offset: int     # in the header's text
    end: int


@dataclasses.dataclass
class FreeFunction:
    namespace: str      # 'stxlib' or 'stxlib::text'
    name: str
    parameters: str     # the parameter list as written, normalised
    header: str
    line: int
    template: bool
    body_in_header: bool
    start: int          # offsets in the header: the declaration's first token,
    end: int            # the end of its ; or body,
    name_offset: int    # its name,
    open_offset: int    # and its parameter list's parentheses
    close_offset: int


@dataclasses.dataclass
class PublicName:
    namespace: str
    name: str
    kind: str           # 'type', 'alias', 'concept', 'object', 'constant', 'namespace', 'enumerator', 'using'
    header: str
    line: int
    condition: str


@dataclasses.dataclass
class Reading:
    names: list[PublicName]
    functions: list[FreeFunction]


def strip_comments_and_literals(text: str) -> str:
    """Blanks comments and literals to spaces, keeping every offset and line
    break, so a token's offset in the result is its offset in the source. A
    literal leaves one 0 in its place."""
    result: list[str] = list(text)
    index: int = 0
    length: int = len(text)

    def blank(first: int, last: int) -> None:
        position: int
        for position in range(first, min(last, length)):
            if result[position] != '\n':
                result[position] = ' '

    while index < length:
        character: str = text[index]
        following: str = text[index + 1] if index + 1 < length else ''
        if character == '/' and following == '/':
            end: int = text.find('\n', index)
            end = length if end < 0 else end
            blank(index, end)
            index = end
            continue
        if character == '/' and following == '*':
            end = text.find('*/', index + 2)
            end = length if end < 0 else end + 2
            blank(index, end)
            index = end
            continue
        if character == 'R' and following == '"' and (index == 0 or not (text[index - 1].isalnum() or text[index - 1] == '_')):
            close: int = text.find('(', index + 2)
            delimiter: str = ')' + text[index + 2:close] + '"'
            end = text.find(delimiter, close) + len(delimiter)
            blank(index, end)
            result[index] = '0'
            index = end
            continue
        if character in ('"', "'") and not (character == "'" and index > 0 and text[index - 1].isalnum()):
            end = index + 1
            while end < length and text[end] != character:
                if text[end] == '\\':
                    end += 1
                elif text[end] == '\n':
                    break
                end += 1
            end += 1
            blank(index, end)
            result[index] = '0'
            index = end
            continue
        index += 1
    return ''.join(result)


def tokenize(text: str) -> list[Token]:
    """Tokens of one header, comments and literals removed. Preprocessor
    lines are dropped; of an #if with an #else or #elif only the first
    branch is kept (STXlib's branches declare the same names), and an #if
    without one marks its tokens with its condition. An #ifndef X followed
    by #define X is an include guard and marks nothing."""
    stripped: str = strip_comments_and_literals(text)
    lines: list[str] = stripped.split('\n')
    conditions: dict[int, str] = conditions_without_else(lines)
    tokens: list[Token] = []
    # Each open conditional: whether its first branch has ended.
    stack: list[bool] = []
    offset: int = 0
    number: int = 0
    while number < len(lines):
        line: str = lines[number]
        directive: str = line.strip()
        line_offset: int = offset
        offset += len(line) + 1
        if directive.startswith('#'):
            while directive.endswith('\\') and number + 1 < len(lines):
                number += 1
                offset += len(lines[number]) + 1
                directive = directive[:-1] + ' ' + lines[number].strip()
            body: str = directive[1:].strip()
            keyword: str = body.split(' ', 1)[0] if body else ''
            if keyword in ('if', 'ifdef', 'ifndef'):
                stack.append(False)
            elif keyword in ('else', 'elif', 'elifdef', 'elifndef') and stack:
                stack[-1] = True
            elif keyword == 'endif' and stack:
                stack.pop()
            number += 1
            continue
        if not any(stack):
            match: re.Match
            for match in TOKEN.finditer(line):
                tokens.append(Token(match.group(0), number + 1, conditions.get(number, ''),
                                    line_offset + match.start(), line_offset + match.end()))
        number += 1
    return tokens


def conditions_without_else(lines: list[str]) -> dict[int, str]:
    """For each line, the conjunction of the enclosing #if conditions that
    have no #else or #elif (include guards excepted)."""
    # First pass: find which #if lines have an else branch.
    has_else: dict[int, bool] = {}
    guard: dict[int, bool] = {}
    text_of: dict[int, str] = {}
    stack: list[int] = []
    number: int
    for number, line in enumerate(lines):
        directive: str = line.strip()
        if not directive.startswith('#'):
            continue
        body: str = directive[1:].strip()
        keyword: str = body.split(' ', 1)[0] if body else ''
        rest: str = body[len(keyword):].strip()
        if keyword in ('if', 'ifdef', 'ifndef'):
            stack.append(number)
            has_else[number] = False
            guard[number] = False
            text_of[number] = rest
            if keyword == 'ifdef':
                text_of[number] = 'defined(' + rest + ')'
            if keyword == 'ifndef':
                following: str = lines[number + 1].strip() if number + 1 < len(lines) else ''
                guard[number] = re.fullmatch(r'#\s*define\s+' + re.escape(rest) + r'(\s.*)?', following) is not None
                text_of[number] = '!defined(' + rest + ')'
        elif keyword in ('else', 'elif', 'elifdef', 'elifndef') and stack:
            has_else[stack[-1]] = True
        elif keyword == 'endif' and stack:
            stack.pop()
    result: dict[int, str] = {}
    stack = []
    for number, line in enumerate(lines):
        directive = line.strip()
        if directive.startswith('#'):
            body = directive[1:].strip()
            keyword = body.split(' ', 1)[0] if body else ''
            if keyword in ('if', 'ifdef', 'ifndef'):
                stack.append(number)
            elif keyword == 'endif' and stack:
                stack.pop()
            continue
        parts: list[str] = [text_of[opening] for opening in stack if not has_else[opening] and not guard[opening]]
        result[number] = ' && '.join('(' + part + ')' for part in parts) if len(parts) > 1 else (parts[0] if parts else '')
    return result


def skip_group(tokens: list[Token], index: int) -> int:
    """From an opening (, [ or {, the index after its closing partner."""
    depth: int = 0
    while index < len(tokens):
        text: str = tokens[index].text
        if text in ('(', '[', '{'):
            depth += 1
        elif text in (')', ']', '}'):
            depth -= 1
            if depth == 0:
                return index + 1
        index += 1
    return index


def skip_template_head(statement: list[Token], index: int) -> int:
    """From `template`, the index after its parameter list's closing >."""
    index += 1
    if index >= len(statement) or statement[index].text != '<':
        return index
    depth: int = 0
    while index < len(statement):
        text: str = statement[index].text
        if text in ('(', '[', '{'):
            index = skip_group(statement, index)
            continue
        if text == '<':
            depth += 1
        elif text == '>':
            depth -= 1
            if depth == 0:
                return skip_requires_clause(statement, index + 1)
        index += 1
    return index


def skip_angle_group(statement: list[Token], index: int) -> int:
    """From <, the index after its closing >."""
    depth: int = 0
    while index < len(statement):
        text: str = statement[index].text
        if text in ('(', '[', '{'):
            index = skip_group(statement, index)
            continue
        if text == '<':
            depth += 1
        elif text == '>':
            depth -= 1
            if depth == 0:
                return index + 1
        index += 1
    return index


def skip_requires_clause(statement: list[Token], index: int) -> int:
    """From after a template head, the index after its requires-clause, if
    any: primaries (a parenthesised expression, or a qualified name with
    template arguments) joined by && and ||."""
    if index >= len(statement) or statement[index].text != 'requires':
        return index
    index += 1
    while index < len(statement):
        while index < len(statement) and statement[index].text == '!':
            index += 1
        if index < len(statement) and statement[index].text == '(':
            index = skip_group(statement, index)
        else:
            while index < len(statement) and (re.fullmatch(r'[A-Za-z_]\w*', statement[index].text)
                                              or statement[index].text == '::'):
                index += 1
                if index < len(statement) and statement[index].text == '<':
                    index = skip_angle_group(statement, index)
        pair: str = ''.join(token.text for token in statement[index:index + 2])
        if pair in ('&&', '||'):
            index += 2
            continue
        return index
    return index


class HeaderReader:
    """Reads one header's namespace-scope declarations."""

    def __init__(self, header: str, tokens: list[Token], reading: Reading) -> None:
        self.header: str = header
        self.tokens: list[Token] = tokens
        self.reading: Reading = reading

    def public(self, path: list[str]) -> bool:
        if not path or path[0] != 'stxlib':
            return False
        part: str
        for part in path:
            if part in ('detail', '<anonymous>'):
                return False
        return True

    def read_scope(self, index: int, path: list[str], foreign: bool) -> int:
        """Reads declarations until the scope's closing brace; returns the
        index after it."""
        statement: list[Token] = []
        while index < len(self.tokens):
            token: Token = self.tokens[index]
            text: str = token.text
            if text == '}' and not statement:
                return index + 1
            if text in ('(', '['):
                end: int = skip_group(self.tokens, index)
                statement.extend(self.tokens[index:end])
                index = end
                continue
            if text == ';':
                self.declaration(statement, path, foreign, token.end)
                statement = []
                index += 1
                continue
            if text == '{':
                index = self.brace(statement, index, path, foreign)
                statement = []
                continue
            statement.append(token)
            index += 1
        return index

    def brace(self, statement: list[Token], index: int, path: list[str], foreign: bool) -> int:
        """A { at namespace scope: a namespace, a linkage block, a class, an
        enumeration, a function body or a braced initialiser. Returns the
        index after whatever the brace opened (and after a trailing
        declarator list up to its ;)."""
        words: list[str] = [token.text for token in statement]
        if 'namespace' in words and '=' not in words:
            position: int = words.index('namespace')
            names: list[str] = [word for word in words[position + 1:] if word not in ('::', 'inline')]
            inner: list[str] = list(path)
            if not names:
                inner.append('<anonymous>')
            # An inline namespace's members are named through its parent.
            inline_names: set[str] = set()
            cursor: int = position + 1
            while cursor < len(words):
                if words[cursor] == 'inline' and cursor + 1 < len(words):
                    inline_names.add(words[cursor + 1])
                cursor += 1
            leading_inline: bool = position > 0 and words[position - 1] == 'inline'
            name: str
            for number, name in enumerate(names):
                if (number == 0 and leading_inline) or name in inline_names:
                    continue
                inner.append(name)
            if self.public(inner) and len(inner) > 1 and inner != path and not (leading_inline and len(names) == 1):
                self.add_name(inner[:-1], inner[-1], 'namespace', statement[0])
            return self.read_scope(index + 1, inner, foreign)
        if words == ['extern'] or words == ['extern', '0']:
            return self.read_scope(index + 1, path, True)
        head: int = 0
        while head < len(statement) and statement[head].text == 'template':
            head = skip_template_head(statement, head)
        body: list[Token] = statement[head:]
        body_words: list[str] = [token.text for token in body]
        key_position: int = self.class_key_position(body_words)
        if key_position >= 0 and '=' not in body_words[:key_position]:
            end: int = skip_group(self.tokens, index)
            if body_words[key_position] == 'enum':
                self.enumeration(body, key_position, index, end, path)
            else:
                name_token: Token | None = self.class_name(body, key_position)
                if name_token is not None and self.public(path) and head == 0 or (name_token is not None and self.public(path)):
                    self.add_name(path, name_token.text, 'type', name_token)
            return self.finish_declarators(end)
        function_name: tuple[int, Token] | None = self.function_name(body)
        end = skip_group(self.tokens, index)
        if function_name is not None and '=' not in body_words[:function_name[0]]:
            self.function(body, function_name, path, foreign, head > 0, True, statement[0].offset,
                          self.tokens[end - 1].end)
            return end
        # A braced initialiser: a variable or constant.
        self.variable(body + [Token('{', self.tokens[index].line, self.tokens[index].condition, self.tokens[index].offset,
                                          self.tokens[index].end)], path)
        return self.finish_declarators(end)

    def finish_declarators(self, index: int) -> int:
        while index < len(self.tokens) and self.tokens[index].text != ';':
            if self.tokens[index].text in ('(', '[', '{'):
                index = skip_group(self.tokens, index)
                continue
            index += 1
        return index + 1

    @staticmethod
    def class_key_position(words: list[str]) -> int:
        position: int
        for position, word in enumerate(words):
            if word == '(':
                return -1
            if word in CLASS_KEYS or word == 'enum':
                return position
        return -1

    @staticmethod
    def class_name(body: list[Token], key_position: int) -> Token | None:
        """The name a class head declares, or None for a specialisation."""
        cursor: int = key_position + 1
        candidate: Token | None = None
        while cursor < len(body):
            text: str = body[cursor].text
            if text in ('(', '['):
                cursor = skip_group(body, cursor)
                continue
            if text == ':' or text == 'final':
                break
            if text == '<':
                return None
            if text == '::':
                candidate = None
                cursor += 1
                continue
            if re.fullmatch(r'[A-Za-z_]\w*', text) and not re.fullmatch(r'[A-Z][A-Z0-9_]+', text) and text not in ('class', 'struct'):
                candidate = body[cursor]
            cursor += 1
        return candidate

    def enumeration(self, body: list[Token], key_position: int, index: int, end: int, path: list[str]) -> None:
        words: list[str] = [token.text for token in body]
        scoped: bool = key_position + 1 < len(words) and words[key_position + 1] in ('class', 'struct')
        name_token: Token | None = self.class_name(body, key_position + (1 if scoped else 0))
        if not self.public(path):
            return
        if name_token is not None:
            self.add_name(path, name_token.text, 'type', name_token)
        if scoped:
            return
        cursor: int = index + 1
        expecting: bool = True
        while cursor < end - 1:
            token: Token = self.tokens[cursor]
            if token.text in ('(', '[', '{'):
                cursor = skip_group(self.tokens, cursor)
                continue
            if expecting and re.fullmatch(r'[A-Za-z_]\w*', token.text):
                self.add_name(path, token.text, 'enumerator', token)
                expecting = False
            elif token.text == ',':
                expecting = True
            cursor += 1

    @staticmethod
    def function_name(body: list[Token]) -> tuple[int, Token] | None:
        """The identifier before the first parenthesised group that names a
        function, as (position, token); None when the declaration names no
        function. An operator is reported with the token `operator`."""
        cursor: int
        for cursor, token in enumerate(body):
            if token.text == 'operator':
                return (cursor, token)
            if token.text != '(' or cursor == 0:
                continue
            before: Token = body[cursor - 1]
            if before.text in NOT_FUNCTION_NAMES or before.text.startswith('__'):
                continue
            if not re.fullmatch(r'[A-Za-z_]\w*', before.text):
                continue
            if re.fullmatch(r'[A-Z][A-Z0-9_]+', before.text):
                continue
            return (cursor - 1, before)
        return None

    def function(self, body: list[Token], found: tuple[int, Token], path: list[str], foreign: bool,
                 template: bool, has_body: bool, start: int, end: int) -> None:
        position: int = found[0]
        token: Token = found[1]
        if token.text == 'operator' or foreign or not self.public(path):
            return
        words: list[str] = [item.text for item in body]
        if 'friend' in words or 'using' in words or 'typedef' in words:
            return
        if position > 0 and words[position - 1] == '::':
            return  # a member or a namespace member defined out of line
        group_end: int = skip_group(body, position + 1)
        after: list[str] = words[group_end:]
        if after[:1] == ['->'] and not has_body:
            return  # a deduction guide
        parameters: str = ' '.join(words[position + 2:group_end - 1])
        self.reading.functions.append(FreeFunction('::'.join(path), token.text, parameters, self.header,
                                                   token.line, template, has_body, start, end, token.offset,
                                                   body[position + 1].offset, body[group_end - 1].offset))
        self.add_name(path, token.text, 'function', token)

    def variable(self, body: list[Token], path: list[str]) -> None:
        if not self.public(path):
            return
        words: list[str] = [token.text for token in body]
        stop: int = len(words)
        for marker in ('=', '{', '['):
            if marker in words:
                stop = min(stop, words.index(marker))
        cursor: int = stop - 1
        while cursor >= 0:
            if re.fullmatch(r'[A-Za-z_]\w*', words[cursor]) and not re.fullmatch(r'[A-Z][A-Z0-9_]+', words[cursor]):
                if cursor > 0 and words[cursor - 1] == '::':
                    return  # a static member defined out of line
                self.add_name(path, words[cursor], 'constant', body[cursor])
                return
            cursor -= 1

    def declaration(self, statement: list[Token], path: list[str], foreign: bool, end: int) -> None:
        if not statement:
            return
        words: list[str] = [token.text for token in statement]
        if words[0] in ('static_assert', 'friend') or words[:2] == ['extern', 'template']:
            return
        head: int = 0
        while head < len(statement) and statement[head].text == 'template':
            head = skip_template_head(statement, head)
        body: list[Token] = statement[head:]
        body_words: list[str] = words[head:]
        if not body_words:
            return
        if body_words[0] == 'using':
            if body_words[1:2] == ['namespace']:
                return
            if '=' in body_words:
                if self.public(path):
                    self.add_name(path, body_words[1], 'alias', body[1])
                return
            if self.public(path) and re.fullmatch(r'[A-Za-z_]\w*', body_words[-1]):
                self.add_name(path, body_words[-1], 'using', body[-1])
            return
        if body_words[0] == 'typedef':
            if self.public(path):
                cursor: int = len(body) - 1
                while cursor > 0 and not re.fullmatch(r'[A-Za-z_]\w*', body_words[cursor]):
                    cursor -= 1
                self.add_name(path, body_words[cursor], 'alias', body[cursor])
            return
        if body_words[0] == 'concept':
            if self.public(path):
                self.add_name(path, body_words[1], 'concept', body[1])
            return
        if 'namespace' in body_words and '=' in body_words:
            if self.public(path):
                self.add_name(path, body_words[body_words.index('namespace') + 1], 'namespace', body[1])
            return
        key_position: int = self.class_key_position(body_words)
        if key_position >= 0 and '=' not in body_words[:key_position]:
            if body_words[key_position] == 'enum':
                self.enumeration(body, key_position, 0, 0, path)
                return
            name_token: Token | None = self.class_name(body, key_position)
            if name_token is not None and self.public(path) and '(' not in body_words:
                self.add_name(path, name_token.text, 'type', name_token)
                return
        found: tuple[int, Token] | None = self.function_name(body)
        if found is not None and '=' not in body_words[:found[0]]:
            self.function(body, found, path, foreign, head > 0, False, statement[0].offset, end)
            return
        if not foreign:
            self.variable(body, path)

    def add_name(self, path: list[str], name: str, kind: str, token: Token) -> None:
        if name.startswith('_'):
            return
        self.reading.names.append(PublicName('::'.join(path), name, kind, self.header, token.line, token.condition))


def read_sources(root: pathlib.Path) -> Reading:
    reading: Reading = Reading([], [])
    directory: pathlib.Path = root / 'include' / 'stxlib'
    header: pathlib.Path
    for header in sorted(directory.glob('*.hpp')):
        if header.name == GENERATED_NAME:
            continue
        tokens: list[Token] = tokenize(header.read_text(encoding='utf-8'))
        reader: HeaderReader = HeaderReader(header.name, tokens, reading)
        index: int = 0
        while index < len(tokens):
            index = reader.read_scope(index, [], False)
    return reading


def overloads(reading: Reading) -> dict[tuple[str, str], list[FreeFunction]]:
    grouped: dict[tuple[str, str], list[FreeFunction]] = {}
    seen: set[tuple[str, str, str]] = set()
    function: FreeFunction
    for function in reading.functions:
        key: tuple[str, str] = (function.namespace, function.name)
        signature: tuple[str, str, str] = (function.namespace, function.name, strip_defaults(function.parameters))
        if signature in seen:
            continue
        seen.add(signature)
        grouped.setdefault(key, []).append(function)
    return grouped


def strip_defaults(parameters: str) -> str:
    """The parameter list without default arguments and parameter names, so
    a declaration and its definition count as one overload."""
    parts: list[str] = []
    depth: int = 0
    current: list[str] = []
    word: str
    for word in parameters.split(' '):
        if word in ('(', '<', '[', '{'):
            depth += 1
        elif word in (')', '>', ']', '}'):
            depth -= 1
        if word == ',' and depth == 0:
            parts.append(' '.join(current))
            current = []
            continue
        current.append(word)
    if current:
        parts.append(' '.join(current))
    cleaned: list[str] = []
    part: str
    for part in parts:
        part = part.split(' = ', 1)[0]
        tokens: list[str] = part.split(' ')
        if len(tokens) > 1 and re.fullmatch(r'[a-z_]\w*', tokens[-1]) and tokens[-1] not in ('const', 'int', 'char', 'bool'):
            tokens = tokens[:-1]
        cleaned.append(' '.join(tokens))
    return ', '.join(cleaned)


def top_level_names(reading: Reading) -> list[PublicName]:
    """The names the header brings in: every public name of namespace
    stxlib, and the first part of each public nested namespace. Functions
    are left out (none may remain; --check refuses them)."""
    chosen: dict[str, PublicName] = {}
    entry: PublicName
    for entry in reading.names:
        if entry.kind == 'function':
            continue
        if entry.namespace == 'stxlib':
            name: str = entry.name
            previous: PublicName | None = chosen.get(name)
            if previous is None or (previous.condition and not entry.condition):
                chosen[name] = entry
            continue
        if entry.namespace.startswith('stxlib::'):
            first: str = entry.namespace.split('::')[1]
            if first not in chosen:
                chosen[first] = PublicName('stxlib', first, 'namespace', entry.header, entry.line, '')
    # Unconditional names first, then each condition's names together.
    return sorted(chosen.values(), key=name_order)


def name_order(entry: PublicName) -> tuple[str, str]:
    return (entry.condition, entry.name)


def render(root: pathlib.Path, reading: Reading) -> str:
    headers: list[str] = sorted(path.name for path in (root / 'include' / 'stxlib').glob('*.hpp')
                                if path.name != GENERATED_NAME)
    names: list[PublicName] = top_level_names(reading)
    lines: list[str] = []
    lines.append('// Generated by tools/generate_prefer_header.py from the public headers;')
    lines.append('// do not edit. The stxlib_prefer_header test fails when it is stale.')
    lines.append('//')
    lines.append("// STXlib's names first, std's after (owner, 2026-12-13). In a scope that")
    lines.append('// writes `using namespace std;`, an unqualified name means STXlib\'s')
    lines.append('// whenever STXlib has that name, and std\'s only when it does not. If')
    lines.append('// STXlib has a function name at all, only STXlib\'s overloads count: every')
    lines.append('// public STXlib function is a function object, and lookup that finds an')
    lines.append('// object does no argument-dependent lookup.')
    lines.append('//')
    lines.append('// Use: include this header twice.')
    lines.append('//   1. At global scope, before any namespace is open: it declares STXlib')
    lines.append('//      (every public header).')
    lines.append('//   2. Inside the namespace or block where `using namespace std;` is')
    lines.append('//      written: it declares each STXlib name there.')
    lines.append('//')
    lines.append('//     #include "stxlib/prefer.hpp"')
    lines.append('//     namespace app {')
    lines.append('//     using namespace std;')
    lines.append('//     #include "stxlib/prefer.hpp"')
    lines.append('//     ...')
    lines.append('//     }')
    lines.append('//')
    lines.append('// Not at global scope: `using namespace std;` makes std\'s names visible')
    lines.append('// as if declared in the global namespace, so a using-declaration there')
    lines.append('// would make every shared name ambiguous rather than STXlib\'s. The second')
    lines.append('// inclusion refuses global scope (a typedef that conflicts with the')
    lines.append("// first's), and the first refuses any other.")
    lines.append('//')
    lines.append('// Members of nested namespaces stay qualified: `text`, `xml`, `io` and the')
    lines.append('// others are brought in as namespace aliases, so write `xml::read`.')
    lines.append('')
    lines.append('#ifndef STXLIB_PREFER_HPP_DECLARED')
    lines.append('#define STXLIB_PREFER_HPP_DECLARED')
    lines.append('')
    header: str
    for header in headers:
        lines.append('#include "stxlib/' + header + '"')
    lines.append('')
    lines.append('namespace stxlib::detail {')
    lines.append('struct prefer_hpp_first_inclusion_is_at_global_scope {};')
    lines.append('struct prefer_hpp_second_inclusion_is_inside_a_namespace_or_block {};')
    lines.append('} // namespace stxlib::detail')
    lines.append('')
    lines.append('// An error on the next line: the first inclusion was not at global scope.')
    lines.append('typedef ::stxlib::detail::prefer_hpp_first_inclusion_is_at_global_scope stxlib_prefer_hpp_scope;')
    lines.append('static_assert(sizeof(::stxlib_prefer_hpp_scope) == 1, "stxlib/prefer.hpp: include it at global scope first");')
    lines.append('')
    lines.append('#else')
    lines.append('')
    lines.append('// An error on the next line ("typedef redefinition with different types"):')
    lines.append('// this inclusion is at global scope; include it inside a namespace or block.')
    lines.append('typedef ::stxlib::detail::prefer_hpp_second_inclusion_is_inside_a_namespace_or_block stxlib_prefer_hpp_scope;')
    lines.append('')
    condition: str = ''
    entry: PublicName
    for entry in names:
        if entry.condition != condition:
            if condition:
                lines.append('#endif')
            if entry.condition:
                lines.append('#if ' + entry.condition)
            condition = entry.condition
        if entry.kind == 'namespace':
            lines.append('namespace ' + entry.name + ' = ::stxlib::' + entry.name + ';')
        else:
            lines.append('using ::stxlib::' + entry.name + ';')
    if condition:
        lines.append('#endif')
    lines.append('')
    lines.append('#endif // STXLIB_PREFER_HPP_DECLARED')
    return '\n'.join(lines) + '\n'


def free_function_findings(reading: Reading) -> list[str]:
    findings: list[str] = []
    function: FreeFunction
    for function in reading.functions:
        findings.append(f'include/stxlib/{function.header}:{function.line}: {function.namespace}::{function.name} '
                        'is a free function; make it a function object (struct '
                        f'{function.name}_t {{ ... operator()(...) const; }}; inline constexpr {function.name}_t '
                        f'{function.name}{{}};)')
    return findings


def collision_findings(reading: Reading) -> list[str]:
    """A name brought in once must mean one entity: a top-level name may not
    also be a nested namespace's name."""
    findings: list[str] = []
    kinds: dict[str, set[str]] = {}
    entry: PublicName
    for entry in reading.names:
        if entry.namespace == 'stxlib':
            kinds.setdefault(entry.name, set()).add('namespace' if entry.kind == 'namespace' else 'entity')
        elif entry.namespace.startswith('stxlib::'):
            kinds.setdefault(entry.namespace.split('::')[1], set()).add('namespace')
    name: str
    for name in sorted(kinds):
        if len(kinds[name]) > 1:
            findings.append(f'stxlib::{name} is both a nested namespace and another entity')
    return findings


def main() -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--root', default=str(pathlib.Path(__file__).resolve().parent.parent))
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--list-functions', action='store_true')
    arguments: argparse.Namespace = parser.parse_args()
    root: pathlib.Path = pathlib.Path(arguments.root)
    reading: Reading = read_sources(root)
    if arguments.list_functions:
        grouped: dict[tuple[str, str], list[FreeFunction]] = overloads(reading)
        key: tuple[str, str]
        for key in sorted(grouped):
            group: list[FreeFunction] = grouped[key]
            files: str = ', '.join(sorted({function.header for function in group}))
            templated: str = ' template' if any(function.template for function in group) else ''
            print(f'{key[0]}::{key[1]}\t{len(group)}\t{files}{templated}')
        print(f'{len(grouped)} name(s), {sum(len(group) for group in grouped.values())} overload(s)')
        return 0
    findings: list[str] = collision_findings(reading)
    text: str = render(root, reading)
    target: pathlib.Path = root / 'include' / 'stxlib' / GENERATED_NAME
    if arguments.check:
        findings.extend(free_function_findings(reading))
        current: str = target.read_text(encoding='utf-8') if target.exists() else ''
        if current != text:
            findings.append(f'{target}: stale; run python3 -I tools/generate_prefer_header.py')
        finding: str
        for finding in findings:
            print(finding)
        if findings:
            return 1
        print('prefer.hpp: current, and every public free function is a function object')
        return 0
    for finding in findings:
        print(finding, file=sys.stderr)
    if findings:
        return 1
    target.write_text(text, encoding='utf-8')
    return 0


if __name__ == '__main__':
    sys.exit(main())
