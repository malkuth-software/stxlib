"""Our form of an SDK macro our sources name that no other family covers (Q9, ruled 2026-12-25):
the definition's meaning, rebuilt from the preprocessor's token list for it.

The preprocessor's listing (`-E -dD`) gives each definition as tokens: no comments, no formatting.
From the definition in force at the end of the variant's umbrella we write:
- its parameters, as they are;
- every macro its body names that we do not write ourselves, expanded in place: an object-like
  one by its own (expanded) body, a function-like one by its body with the arguments the
  definition passes (`##` and `#` as the preprocessor applies them); a paste with one of our own
  parameters stays, and the macros the paste can form (`__AVAILABILITY_INTERNAL##_osx`) are written
  too, each in this same form (support);
- every other name must be one we declare (a function, variable, type, tag, enumerator, class or
  protocol), a macro we write, a parameter, or the language's own (keywords, builtins, attribute
  and pragma operands, members after `.` and `->`): `names` lists them for the reach, and one we do
  not declare fails the run.

Nothing here copies the header's text: the tokens are the compiler's, the expansion ours.
"""

import json
import pathlib
import re
from typing import Callable, Iterable, Optional

TOKEN = re.compile(r'\s*(?:'
                   r'(?P<string>[LuU]?8?"(?:\\.|[^"\\])*"|[LuU]?\'(?:\\.|[^\'\\])*\')|'
                   r'(?P<number>\.?\d(?:[A-Za-z0-9_.]|[eEpP][+-])*)|'
                   r'(?P<name>[A-Za-z_][A-Za-z0-9_]*)|'
                   r'(?P<punct>\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||\+=|-=|\*=|/=|%=|&=|\|=|\^=|##|::|'
                   r'[-+*/%<>=!~&|^?:;,.()\[\]{}#@]))')

# The language's own words, never a name of the SDK's: the pinned clang's keywords and builtins per
# source language (language_words.json, written by language_words.py from clang's TokenKinds.def
# and Builtins.td), the preprocessor's own (clang's Preprocessor: its builtin macros and operators),
# and what clang declares implicitly (Sema, ASTContext: the va_list and int128 types; in
# Objective-C id, Class, SEL, Protocol, instancetype, and a method's self, _cmd and super).
WORDS = json.loads((pathlib.Path(__file__).resolve().parent / 'language_words.json').read_text(encoding='utf-8'))
PREPROCESSOR = {'_Pragma', '__VA_ARGS__', '__VA_OPT__', 'defined', '__FILE__', '__LINE__', '__COUNTER__',
                '__INCLUDE_LEVEL__', '__BASE_FILE__', '__FILE_NAME__', '__DATE__', '__TIME__', '__TIMESTAMP__',
                '__MODULE__', '__has_feature', '__has_extension', '__has_builtin', '__has_constexpr_builtin',
                '__has_attribute', '__has_c_attribute', '__has_cpp_attribute', '__has_declspec_attribute',
                '__has_include', '__has_include_next', '__has_warning', '__has_embed', '__is_identifier',
                '__building_module', '__is_target_arch', '__is_target_vendor', '__is_target_os',
                '__is_target_environment', '__is_target_variant_os', '__is_target_variant_environment'}
PREDECLARED = {'__builtin_va_list', '__int128_t', '__uint128_t'}
OBJC_PREDECLARED = {'id', 'Class', 'SEL', 'Protocol', 'instancetype', 'self', '_cmd', 'super'}
# Our variants' languages (emit.LANGUAGES) in the table's names.
TABLE_LANGUAGE = {'objc': 'objc++', 'plain': 'c++', 'c': 'c', 'objc-c': 'objc'}


def language_words(language: str = 'objc') -> set:
    """The words of one variant's language (emit's 'objc', 'plain', 'c', 'objc-c')."""
    table = TABLE_LANGUAGE.get(language, language)
    return set(WORDS['keywords'][table]) | set(WORDS['builtins']) | PREPROCESSOR | PREDECLARED | \
        (OBJC_PREDECLARED if table.startswith('objc') else set())


LANGUAGE = language_words('objc')
# The target builtins (BuiltinsAArch64.td, BuiltinsX86.td) all share clang's prefix.
BUILTIN = re.compile(r'^__builtin_')
# Operands the compiler reads that name nothing of ours: `__attribute__((availability(macosx, ...)))`.
OPAQUE = {'__attribute__', '__attribute', '__declspec', '_Pragma', '__asm', '__asm__', 'asm', '__has_feature',
          '__has_attribute', '__has_extension', '__has_builtin', '__has_include'}
SUFFIX = re.compile(r'^[uUlL]+$|^[0-9]')


class Failure(Exception):
    """A definition this form cannot rebuild."""


def tokens(text: str) -> list:
    found, position = [], 0
    while text[position:].strip():
        match = TOKEN.match(text, position)
        if not match:
            raise Failure('a token this form does not read: %r' % text[position:position + 12])
        position = match.end()
        found.append(match.group(match.lastgroup))
    return found


def parameters_of(spelled: str) -> list:
    """`(x, y)` → ['x', 'y']; `(...)` → ['__VA_ARGS__']; `` → [] (object-like)."""
    inner = spelled.strip()[1:-1] if spelled.strip() else ''
    names = [item.strip() for item in inner.split(',') if item.strip()]
    return ['__VA_ARGS__' if name == '...' else name for name in names]


def closing(items: list, start: int) -> int:
    depth = 0
    for index in range(start, len(items)):
        if items[index] == '(':
            depth += 1
        elif items[index] == ')':
            depth -= 1
            if depth == 0:
                return index
    raise Failure('unbalanced parentheses')


def split_arguments(items: list) -> list:
    found, current, depth = [], [], 0
    for item in items:
        if item == ',' and depth == 0:
            found.append(current)
            current = []
            continue
        depth += item == '('
        depth -= item == ')'
        current.append(item)
    found.append(current)
    return found


class Expander:
    """One variant's expansion: `definition(name)` gives (parameters, body) of the macro in force
    at the end of the umbrella (None when it is not one); `written(name)` whether a block of ours
    writes it (then it stays a name)."""

    def __init__(self, definition: Callable, written: Callable, families: Callable,
                 words: Optional[set] = None) -> None:
        self.definition = definition
        self.words = LANGUAGE if words is None else words
        self.written = written
        # `families(prefix, suffix)`: the macro names a paste of a parameter can form.
        self.families = families
        self.support: set = set()

    def form(self, name: str) -> tuple:
        """(the `#define` text, the names it uses) of a macro in our form."""
        found = self.definition(name)
        if found is None:
            raise Failure('no definition')
        spelled, body = found
        parameters = parameters_of(spelled)
        expanded = self.expand(tokens(body), set(parameters), frozenset({name}), 0)
        head = '%s(%s)' % (name, ', '.join('...' if item == '__VA_ARGS__' else item for item in parameters)) \
            if spelled.strip() else name
        text = ('#define %s %s' % (head, ' '.join(expanded))).rstrip()
        return text, names_used(expanded, set(parameters), self.words)

    def expand(self, items: list, parameters: set, hidden: frozenset, depth: int) -> list:
        if depth > 32:
            raise Failure('macros nested more than 32 deep')
        out: list = []
        index = 0
        while index < len(items):
            item = items[index]
            pasted = (index + 1 < len(items) and items[index + 1] == '##') or (index and items[index - 1] == '##')
            if item == '##':
                left, right = out[-1] if out else '', items[index + 1] if index + 1 < len(items) else ''
                if left in parameters or right in parameters:
                    # A paste with our parameter: it stays; what it can form is written too.
                    other = right if left in parameters else left
                    if re.match(r'^[A-Za-z_]', other) and not SUFFIX.match(other):
                        for formed in self.families(other if right in parameters else '', other if left in parameters
                                                    else ''):
                            if formed not in hidden and not self.written(formed):
                                self.support.add(formed)
                    out.append('##')
                    index += 1
                    continue
                # Both sides known: paste now and read the result again.
                out.pop()
                joined = tokens(str(left) + str(right))
                rest = self.expand(joined + items[index + 2:], parameters, hidden, depth + 1)
                return out + rest
            if not re.match(r'^[A-Za-z_]', item) or item in parameters or pasted or item in hidden:
                out.append(item)
                index += 1
                continue
            found = self.definition(item)
            calls = found is not None and found[0].strip() and index + 1 < len(items) and items[index + 1] == '('
            # A macro we write stays a name, except a call to one that pastes or stringifies a
            # parameter: its arguments there are not expanded first, so the call is expanded here,
            # with the arguments as written (`__OSX_AVAILABLE_STARTING(__MAC_10_6, ...)` pastes
            # __MAC_10_6, not 1060; the argument it drops is gone).
            if self.written(item) and not (calls and raw_parameters(found)):
                out.append(item)
                index += 1
                continue
            if found is None:
                out.append(item)
                index += 1
                continue
            spelled, body = found
            if not spelled.strip():
                out += self.expand(tokens(body), parameters, hidden | {item}, depth + 1)
                index += 1
                continue
            if index + 1 >= len(items) or items[index + 1] != '(':
                out.append(item)  # a function-like macro's name alone is no call
                index += 1
                continue
            close = closing(items, index + 1)
            arguments = split_arguments(items[index + 2:close])
            names = parameters_of(spelled)
            body_items = substitute(tokens(body), names, arguments)
            out += self.expand(body_items, parameters, hidden | {item}, depth + 1)
            index = close + 1
        return out


def raw_parameters(definition: tuple) -> set:
    """The parameters a function-like body pastes (`##`) or stringifies (`#`)."""
    names = set(parameters_of(definition[0]))
    body = tokens(definition[1])
    found = set()
    for index, item in enumerate(body):
        if item in names and ((index and body[index - 1] in ('#', '##')) or
                              (index + 1 < len(body) and body[index + 1] == '##')):
            found.add(item)
    return found


def substitute(body: list, names: list, arguments: list) -> list:
    """A function-like macro's body with the arguments in place: `#x` makes a string of one,
    `__VA_ARGS__` takes the rest."""
    if names and names[-1] == '__VA_ARGS__' and len(arguments) >= len(names):
        rest = arguments[len(names) - 1:]
        joined = []
        for position, argument in enumerate(rest):
            joined += ([','] if position else []) + argument
        arguments = arguments[:len(names) - 1] + [joined]
    if names and len(arguments) != len(names) and not (arguments == [[]] and not names):
        raise Failure('%d arguments where %d parameters' % (len(arguments), len(names)))
    table = dict(zip(names, arguments))
    out: list = []
    index = 0
    while index < len(body):
        item = body[index]
        if item == '#' and index + 1 < len(body) and body[index + 1] in table:
            text = ' '.join(table[body[index + 1]])
            out.append('"%s"' % text.replace('\\', '\\\\').replace('"', '\\"'))
            index += 2
            continue
        out += table.get(item, [item])
        index += 1
    return out


def names_used(items: list, parameters: set, words: Optional[set] = None) -> list:
    """The names a rebuilt form uses that must be ours: not the language's, a builtin, a parameter,
    a member (after `.` or `->`), a pasted operand, or inside an attribute's or pragma's operands."""
    words = LANGUAGE if words is None else words
    found = []
    index = 0
    while index < len(items):
        item = items[index]
        if item in OPAQUE and index + 1 < len(items) and items[index + 1] == '(':
            index = closing(items, index + 1) + 1
            continue
        if re.match(r'^[A-Za-z_]', item) and item not in parameters and item not in words and \
                not BUILTIN.match(item) and not (index and items[index - 1] in ('.', '->', '@', '##')) and \
                not (index + 1 < len(items) and items[index + 1] == '##') and item not in found:
            found.append(item)
        index += 1
    return found


def resolve(names: Iterable[str], keys: dict, words: Callable) -> tuple:
    """({block key}, [name we do not declare]): each name's block in one variant. `keys` maps a
    name to the keys of blocks of that name (`struct stat` under `stat` too); `words(name)` the
    keys of blocks whose text declares it (an enumerator)."""
    deps, missing = set(), []
    for name in names:
        found = keys.get(name) or words(name)
        if found:
            deps.add(sorted(found)[0])
        else:
            missing.append(name)
    return deps, missing


def block_keys(blocks: dict) -> dict:
    """{name: {key}} of one variant's blocks: by the key's name and, for a tag, its name alone."""
    table: dict = {}
    for key in blocks:
        name = str(key[1])
        table.setdefault(name, set()).add(key)
        if ' ' in name:
            table.setdefault(name.split()[-1], set()).add(key)
    return table


def declared_words(blocks: dict, kinds: Optional[set] = None) -> Callable:
    """`words(name)`: the keys of the enum and typedef blocks whose text names it (an enumerator)."""
    kinds = kinds or {'enum', 'typedef'}
    index: dict = {}
    for key, block in blocks.items():
        if key[0] in kinds:
            for word in set(re.findall(r'[A-Za-z_][A-Za-z0-9_]*', block.text)):
                index.setdefault(word, set()).add(key)
    return lambda name: index.get(name, set())


def resolve_with_support(names: Iterable[str], keys: dict, words: Callable, expander: 'Expander',
                         added: dict) -> tuple:
    """`resolve`, where an SDK macro left in a form (one no block of ours writes: a name a paste or
    an unexpanded argument leaves, or a macro whose block a variant does not write) is never a
    failure by itself: it is written as a support macro in this same form (an integer macro as
    its value), and its own names resolved the same way. `added` collects {name: (text, deps)};
    the names returned missing are non-macros we do not declare, through any support macro."""
    deps, missing = resolve(names, keys, words)
    still = []
    for name in missing:
        if name in added:
            deps.add(('form', name))
            continue
        if expander.definition(name) is None:
            still.append(name)
            continue
        before = set(expander.support)
        try:
            text, used = expander.form(name)
        except Failure:
            still.append(name)
            continue
        added[name] = (text, set())
        keys[name] = {('form', name)}
        formed = sorted(set(expander.support) - before)
        sub_deps, sub_missing = resolve_with_support([item for item in used + formed if item != name], keys, words,
                                                     expander, added)
        added[name] = (text, sub_deps)
        still += [item for item in sub_missing if item not in still]
        deps.add(('form', name))
    return deps, still
