#!/usr/bin/env python3
"""A census of what in the SDK makes a header's content depend on its context.

Usage (on the M4, with the pinned SDK; never elsewhere):
  python3 -I tools/macos_api/census.py --out <dir> [--root <stxlib checkout>] [--sdk <path>]

It walks every header in the include graph of every public root (roots.txt, as generate.py
chooses them), for each variant: arm64 and x86_64; C, C++, Objective-C and Objective-C++; the pinned SDK and
clang's own headers. It records one row per instance of every preprocessor construct and
declaration pattern that can make content depend on context, keyed by file:line, with the
variants it occurs in, and gives each row a class. A row that fits no class is "unclassified".

Outputs, under --out:
- census.json: {"rows": [{class, file, line, name, detail, variants}], "config": {macro: {variant:
  value}}, "counts": {class: count}}. `detail` may quote the SDK's text: census.json stays on
  the Mac.
- census_summary.txt: the count of each class and ten examples of each, as names and file:line
  only (no header text).

The census reads what generate.py reads (its Run: the headers, the umbrella, the toolchain) and
uses fragments.py's readers (listings, the include graph, the directive reader); it decides
nothing about the generated text.
"""

import argparse
import collections
import concurrent.futures
import json
import pathlib
import re
import sys
import tempfile
from typing import Iterable, Optional

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import ast_stream  # noqa: E402
import fragments  # noqa: E402
import generate  # noqa: E402
import model as model_module  # noqa: E402
import probes  # noqa: E402

ARCHITECTURES = ('arm64', 'x86_64')
# C (.c), C++ (plain: -x c++), Objective-C (objc-c: -x objective-c, a .m unit), Objective-C++ (objc:
# -x objective-c++, a .mm unit), as probes.compile_flags compiles them.
LANGUAGES = ('c', 'plain', 'objc-c', 'objc')
VARIANTS = tuple((arch, language) for arch in ARCHITECTURES for language in LANGUAGES)

# Macros that are our configuration (ruling 1): the compiler's, the SDK's configuration and
# availability macros, the architecture's. Their values are recorded per variant.
CONFIG_PATTERN = re.compile(
    r'^(__DARWIN_|__MAC_|__IPHONE_|__TV_|__WATCH_|__VISION_|__DRIVERKIT_|__API_|__AVAILABILITY|__OSX_|'
    r'TARGET_|__ENVIRONMENT_|_POSIX_C_SOURCE$|_POSIX_SOURCE$|_XOPEN_SOURCE|_DARWIN_C_SOURCE$|_ANSI_SOURCE$|'
    r'_NONSTD_SOURCE$|_FORTIFY_SOURCE$|_USE_FORTIFY_LEVEL$|__STDC|__cplusplus$|__OBJC|__clang|__GNUC|__LP64__$|'
    r'__ILP32__$|__arm|__aarch64|__x86_64|__i386|__BLOCKS__$|__OPTIMIZE|__STRICT_ANSI__$|__SIZEOF_|__BIGGEST|'
    r'__BYTE_ORDER|__LITTLE_ENDIAN__$|__BIG_ENDIAN__$|__ppc|__APPLE__$|__MACH__$|__CHAR_|__WCHAR_|__INT|__UINT|'
    r'__SIZE_|__PTRDIFF_|__LONG_|__FLT|__DBL|__LDBL|__has_|__is_target_|__ptrauth|__swift__$|__SWIFT)')
# The compiler's own tests in #if: fixed by our configuration; __has_include is a class of its own.
COMPILER_TESTS = re.compile(r'\b(__has_feature|__has_extension|__has_attribute|__has_cpp_attribute|__has_c_attribute|'
                            r'__has_builtin|__has_warning|__has_declspec_attribute|__building_module|__is_target_arch|'
                            r'__is_target_os|__is_target_vendor|__is_target_environment|__is_target_variant_os|'
                            r'__is_target_variant_environment|__has_constexpr_builtin)\s*\(([^()]*(?:\([^()]*\))?[^()]*)\)')
HAS_INCLUDE = re.compile(r'\b(__has_include_next|__has_include)\s*\(\s*([<"][^>"]*[>"])\s*\)')
INCLUDE_DIRECTIVE = re.compile(r'^#\s*(include|import|include_next|__include_macros)\b\s*(.*)$')
OTHER_DIRECTIVE = re.compile(r'^#\s*([A-Za-z_]*)\b\s*(.*)$')
EXPLICIT_TAG = re.compile(r'^\s*(?:typedef\s+)?(struct|union|enum|class)\s+([A-Za-z_][A-Za-z0-9_]*)\s*;')
# Top-level declaration kinds outside the model's (model.C_KINDS, model.OBJC_KINDS) that we know.
OTHER_DECL_KINDS = {'EmptyDecl', 'StaticAssertDecl', 'FileScopeAsmDecl', 'PragmaCommentDecl', 'PragmaDetectMismatchDecl',
                    'NamespaceDecl', 'UsingDirectiveDecl', 'UsingDecl', 'UsingShadowDecl', 'TypeAliasDecl',
                    'ClassTemplateDecl', 'FunctionTemplateDecl', 'ObjCCompatibleAliasDecl', 'ObjCImplementationDecl',
                    'ObjCCategoryImplDecl', 'TranslationUnitDecl', 'ExportDecl', 'TopLevelStmtDecl'}


def variant_name(variant: tuple) -> str:
    return '%s %s' % variant


class Census:
    """The rows: {(class, file, line, name): {'detail': str, 'variants': set}}."""

    def __init__(self) -> None:
        self.rows: dict[tuple, dict] = {}
        self.config: dict[str, dict] = {}

    def add(self, kind: str, file: str, line: int, name: str = '', detail: str = '',
            variants: Iterable[str] = ()) -> None:
        row = self.rows.setdefault((kind, file, line, name), {'detail': detail, 'variants': set()})
        if detail and not row['detail']:
            row['detail'] = detail
        row['variants'].update(variants)

    def counts(self) -> dict:
        return dict(sorted(collections.Counter(key[0] for key in self.rows).items()))

    def document(self) -> dict:
        rows = [{'class': kind, 'file': file, 'line': line, 'name': name, 'detail': row['detail'],
                 'variants': sorted(row['variants'])} for (kind, file, line, name), row in sorted(self.rows.items())]
        return {'rows': rows, 'config': self.config, 'counts': self.counts()}

    def summary(self) -> str:
        by_class: dict[str, list] = collections.defaultdict(list)
        for kind, file, line, name in sorted(self.rows):
            by_class[kind].append((name, file, line))
        lines = ['# tools/macos_api/census.py: rows per class, with ten examples each (names and file:line only).',
                 '%d rows, %d classes; unclassified: %d' % (len(self.rows), len(by_class), len(by_class.get('unclassified', [])))]
        for kind in sorted(by_class, key=lambda item: (item != 'unclassified', item)):
            entries = by_class[kind]
            lines.append('')
            lines.append('%s: %d' % (kind, len(entries)))
            for name, file, line in entries[:10]:
                lines.append('  %s %s:%d' % (name or '-', file, line))
        return '\n'.join(lines) + '\n'


# --- the text of one header ------------------------------------------------------------------------------
class HeaderText:
    """One header's directives, conditional blocks, include guard and macro definitions."""

    def __init__(self, path: str, lines: list) -> None:
        self.path = path
        self.lines = lines
        self.directives = fragments.directive_lines(lines)
        self.blocks = fragments.conditional_blocks(lines)
        self.guard = fragments.include_guard(lines)
        self.defines: list[tuple] = []  # (line, name, body)
        self.undefs: list[tuple] = []
        for number, text in self.directives:
            match = re.match(r'^#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?\s*(.*)$', text)
            if match:
                self.defines.append((number, match.group(1), (match.group(2) or '') + ' ' + ' '.join(match.group(3).split())))
            match = re.match(r'^#\s*undef\s+([A-Za-z_][A-Za-z0-9_]*)', text)
            if match:
                self.undefs.append((number, match.group(1)))

    def is_guard(self, block: list) -> bool:
        return bool(self.guard) and (block[0], block[1]) == self.guard[:2]

    def around(self, line: int) -> list:
        """The conditional blocks around a line, outermost first, the include guard left out."""
        return sorted((block for block in self.blocks if block[0] < line < block[1] and not self.is_guard(block)),
                      key=lambda block: block[0])


def expression_macros(expression: str) -> tuple[set, set, set]:
    """(macros an #if expression names, compiler tests it makes, headers __has_include asks for)."""
    tests = {match.group(1) for match in COMPILER_TESTS.finditer(expression)}
    includes = {match.group(2) for match in HAS_INCLUDE.finditer(expression)}
    rest = HAS_INCLUDE.sub(' 1 ', COMPILER_TESTS.sub(' 1 ', expression))
    rest = re.sub(r'\b\d[\w.]*\b', ' ', rest)
    rest = re.sub(r"'(?:[^'\\]|\\.)*'", ' ', rest)
    names = set(model_module.IDENTIFIER.findall(rest)) - {'defined'}
    return names, tests, includes


def expression_shape(kind: str, expression: str, elif_: bool) -> str:
    """'defined' (a single #ifdef/#ifndef/[!]defined(M)), 'value' (one macro's value, alone or
    compared), 'compound' (more than one term), each with '-elif' where the block has an #elif."""
    if kind in ('ifdef', 'ifndef'):
        shape = 'defined'
    elif fragments.DEFINED.match(expression):
        shape = 'defined'
    else:
        names, tests, includes = expression_macros(expression)
        terms = len(names) + len(tests) + len(includes)
        shape = 'compound' if terms > 1 or re.search(r'&&|\|\|', expression) else 'value'
    return shape + ('-elif' if elif_ else '')


class Index:
    """What every header read defines and guards, across the census: the categories of a macro
    a condition tests."""

    def __init__(self, texts: dict, predefined: set) -> None:
        self.texts = texts
        self.predefined = predefined
        self.defined_in: dict[str, set] = collections.defaultdict(set)
        self.guards: dict[str, str] = {}
        self.once: dict[str, set] = collections.defaultdict(set)
        for path, text in texts.items():
            for _, name, _ in text.defines:
                self.defined_in[name].add(path)
            if text.guard:
                self.guards[text.guard[2]] = path
            for block in text.blocks:
                macro = once_macro(text, block)
                if macro:
                    self.once[macro].add(path)

    def category(self, macro: str, path: str) -> str:
        if macro in self.predefined or CONFIG_PATTERN.match(macro):
            return 'config'
        if macro in self.guards and self.guards[macro] != path:
            return 'guard'
        if macro in self.once and (self.once[macro] - {path} or len(self.once[macro]) > 1):
            return 'once'
        others = self.defined_in.get(macro, set()) - {path}
        if others:
            return 'cross'
        if path in self.defined_in.get(macro, set()):
            return 'same'
        return 'undefined'


def once_macro(text: HeaderText, block: list) -> Optional[str]:
    """M when a block is `#ifndef M` (or `#if !defined(M)`) that defines M inside, and no include
    guard: a once-block."""
    if text.is_guard(block) or block[5]:
        return None
    condition = fragments.single_condition(block, block[0] + 1)
    if condition is None or condition[0] != 'ifndef':
        return None
    macro = condition[1]
    end = block[4] or block[1]
    if any(name == macro and block[0] < line < end for line, name, _ in text.defines):
        return macro
    return None


def text_rows(texts: dict, index: Index) -> list:
    """(class, file, line, name, detail) of every construct in the headers' text."""
    rows = []
    for path, text in sorted(texts.items()):
        label = fragments.label(path)
        if text.guard:
            rows.append(('include-guard', label, text.guard[0], text.guard[2], ''))
        for number, directive in text.directives:
            include = INCLUDE_DIRECTIVE.match(directive)
            other = OTHER_DIRECTIVE.match(directive)
            word = other.group(1) if other else ''
            if include:
                kind, target = include.group(1), include.group(2).strip()
                if not re.match(r'^[<"]', target):
                    rows.append(('include-computed', label, number, target.split()[0] if target else '', directive))
                elif kind == 'include_next':
                    rows.append(('include-next', label, number, target.strip('<>"'), ''))
                elif kind == '__include_macros':
                    rows.append(('include-macros', label, number, target.strip('<>"'), ''))
                elif kind == 'import':
                    rows.append(('import', label, number, target.strip('<>"'), ''))
                if text.around(number):
                    inner = text.around(number)[-1]
                    rows.append(('include-conditional', label, number, target.strip('<>"'),
                                 '#%s %s' % (inner[2], inner[3])))
            elif word in ('if', 'ifdef', 'ifndef', 'elif', 'elifdef', 'elifndef', 'else', 'endif', 'define'):
                continue
            elif word == 'undef':
                name = directive.split()[1] if len(directive.split()) > 1 else ''
                redefined = any(name == defined and line > number for line, defined, _ in text.defines)
                rows.append(('undef-redefine' if redefined else 'undef', label, number, name, ''))
            elif word == 'pragma':
                words = other.group(2).split()
                head = ' '.join(words[:2]) if words[:1] == ['clang'] else (words[0] if words else '')
                head = head.split('(')[0]
                if head in ('once',):
                    rows.append(('pragma-once', label, number, '', ''))
                elif head in ('push_macro', 'pop_macro'):
                    rows.append(('pragma-push-pop-macro', label, number, other.group(2), ''))
                elif head == 'pack':
                    rows.append(('pragma-pack', label, number, '', other.group(2)))
                elif head in ('mark', 'clang assume_nonnull', 'clang diagnostic', 'GCC diagnostic', 'clang attribute',
                              'clang system_header', 'GCC system_header', 'clang arc_cf_code_audited', 'redefine_extname',
                              'weak', 'options', 'clang optimize', 'clang final', 'clang deprecated', 'clang restrict_expansion',
                              'clang max_tokens_here', 'clang module', 'clang __debug', 'clang section'):
                    rows.append(('pragma-' + head.replace(' ', '-').replace('_', '-'), label, number, '', ''))
                else:
                    rows.append(('unclassified', label, number, 'pragma ' + head, directive))
            elif word in ('error', 'warning'):
                rows.append(('diagnostic-' + word, label, number, '', directive))
            elif word in ('ident', 'sccs'):
                rows.append(('ident', label, number, '', ''))
            elif word == 'line' or re.match(r'^#\s*\d', directive):
                rows.append(('line-directive', label, number, '', directive))
            elif word == '' and directive.strip() == '#':
                continue  # the null directive
            else:
                rows.append(('unclassified', label, number, '#' + word, directive))
        for block in text.blocks:
            if text.is_guard(block):
                continue
            macro = once_macro(text, block)
            if macro:
                shared = len(index.once.get(macro, ())) > 1
                rows.append(('once-macro-shared' if shared else 'once-block', label, block[0], macro, ''))
                continue
            names, tests, includes = expression_macros(block[3]) if block[2] == 'if' else ({block[3]}, set(), set())
            categories = {index.category(name, path) for name in names}
            if tests:
                categories.add('config')
            if includes:
                categories.add('has-include')
            shape = expression_shape(block[2], block[3], block[5])
            outer = [each for each in text.around(block[0]) if each is not block]
            nested = any(category not in ('config',) for each in outer
                         for category in {index.category(name, path)
                                          for name in (expression_macros(each[3])[0] if each[2] == 'if' else {each[3]})})
            kind = 'cond-%s-%s%s' % (shape, '+'.join(sorted(categories)) or 'constant',
                                     '-nested' if nested and categories - {'config'} else '')
            rows.append((kind, label, block[0], ','.join(sorted(names | tests)), '#%s %s' % (block[2], block[3])))
    # clang's headers that choose what they declare by `__need_X` (stddef.h: `#if defined(__need_size_t)`),
    # and the SDK's includes that select (`#define __need_size_t` before `#include <stddef.h>`).
    for path, text in sorted(texts.items()):
        label = fragments.label(path)
        for block in text.blocks:
            needs = sorted(name for name in (expression_macros(block[3])[0] if block[2] == 'if' else {block[3]})
                           if name.startswith('__need_'))
            if needs and fragments.resource_name(path):
                rows.append(('resource-need-selection', label, block[0], ','.join(needs), '#%s %s' % (block[2], block[3])))
        pending = {}
        for number, directive in text.directives:
            define = re.match(r'^#\s*define\s+(__need_[A-Za-z0-9_]+)', directive)
            if define:
                pending[define.group(1)] = number
                continue
            undo = re.match(r'^#\s*undef\s+(__need_[A-Za-z0-9_]+)', directive)
            if undo:
                pending.pop(undo.group(1), None)
                continue
            include = INCLUDE_DIRECTIVE.match(directive)
            if include and pending:
                # The selection is the next include's (the header undefines what it was asked for).
                rows.append(('include-need-selection', label, number, ','.join(sorted(pending)), directive))
                pending = {}
    # A header's guard another header tests.
    testers: dict[str, set] = collections.defaultdict(set)
    for path, text in texts.items():
        for block in text.blocks:
            if text.is_guard(block):
                continue
            names = expression_macros(block[3])[0] if block[2] == 'if' else {block[3]}
            for name in names:
                if name in index.guards and index.guards[name] != path:
                    testers[name].add(path)
    for name, paths in sorted(testers.items()):
        holder = index.guards[name]
        rows.append(('guard-tested-elsewhere', fragments.label(holder), texts[holder].guard[0], name,
                     ', '.join(sorted(fragments.label(path) for path in paths))))
    # Every macro defined at more than one site, alike or not.
    sites: dict[str, list] = collections.defaultdict(list)
    for path, text in texts.items():
        for line, name, body in text.defines:
            if text.guard and name == text.guard[2]:
                continue
            sites[name].append((path, line, body))
    for name, entries in sorted(sites.items()):
        if len({(path, line) for path, line, _ in entries}) < 2:
            continue
        kind = 'macro-multi-site-same' if len({body for _, _, body in entries}) == 1 else 'macro-multi-site-differ'
        for path, line, body in entries:
            rows.append((kind, fragments.label(path), line, name, ''))
    return rows


# --- include structure -------------------------------------------------------------------------------------
def cycle_rows(edges: dict) -> list:
    """Every file in an include cycle (a strongly connected set of more than one file, or a file
    that includes itself), by Tarjan's algorithm."""
    index_of, low, stack, on_stack, rows = {}, {}, [], set(), []
    counter = [0]
    sys.setrecursionlimit(max(10000, sys.getrecursionlimit()))

    def visit(node: str) -> None:
        index_of[node] = low[node] = counter[0]
        counter[0] += 1
        stack.append(node)
        on_stack.add(node)
        for target in edges.get(node, ()):
            if target not in index_of:
                visit(target)
                low[node] = min(low[node], low[target])
            elif target in on_stack:
                low[node] = min(low[node], index_of[target])
        if low[node] == index_of[node]:
            component = []
            while True:
                item = stack.pop()
                on_stack.discard(item)
                component.append(item)
                if item == node:
                    break
            if len(component) > 1 or node in edges.get(node, ()):
                names = sorted(fragments.label(item) for item in component)
                for item in component:
                    rows.append(('include-cycle', fragments.label(item), 0, '', ' '.join(names)))
    for node in sorted(edges):
        if node not in index_of:
            visit(node)
    return rows


def reading_rows(graph: fragments.Graph, umbrella: fragments.Listing, texts: dict, index: Index) -> list:
    """Every item (an include, a macro definition, a line with content) that a header reads in
    one public header's own reading and not in the umbrella's, or the other way, with what
    decides it: the include's target read before, or the SDK's directive around it."""
    rows = []
    cache: dict[tuple, frozenset] = {}

    def items(listing: fragments.Listing, key: str, file: str) -> frozenset:
        if (key, file) not in cache:
            cache[(key, file)] = frozenset(graph.items(listing, file))
        return cache[(key, file)]

    for header, alone in sorted(graph.listings.items()):
        for file in alone.entered:
            if file not in umbrella.enter_seq or file not in texts:
                continue
            if alone.lines.get(file) == umbrella.lines.get(file) and \
                    alone.includes.get(file) == umbrella.includes.get(file) and \
                    alone.defines.get(file) == umbrella.defines.get(file):
                continue  # read alike: no item can differ
            here, there = items(alone, header, file), items(umbrella, '', file)
            if here == there:
                continue
            text = texts[file]
            common = {key if kind == 'line' else key[0] for kind, key in here & there if kind in ('line', 'include')}
            for item in sorted(here ^ there):
                in_alone = item in here
                line = item[1] if item[0] == 'line' else item[1][0]
                where = 'alone' if in_alone else 'umbrella'
                name = item[1][1] if item[0] == 'define' else (fragments.label(item[1][1]) if item[0] == 'include' else '')
                if item[0] == 'include' and fragments.reached_before(umbrella if in_alone else alone, file, line, item[1][1]):
                    rows.append(('diff-include-already-read', fragments.label(file), line, name, where))
                    continue
                condition, found = fragments.sdk_directive(
                    text.blocks, line, common, text.guard,
                    lambda block: fragments.fixed_block(block, file, [umbrella, alone]))
                if condition is None:
                    reason = ('no-directive' if 'no directive' in found else 'compound' if 'compound' in found else
                              'nested' if 'nested' in found else 'same-both' if 'same in both' in found else 'other')
                    rows.append(('diff-%s-%s' % (item[0], reason), fragments.label(file), line, name, found))
                    continue
                category = index.category(condition[1], file)
                rows.append(('diff-%s-single-%s' % (item[0], category), fragments.label(file), line,
                             name or condition[1], '#%s %s (%s)' % (condition[0], condition[1], where)))
    return rows


# --- declarations ----------------------------------------------------------------------------------------
def source_line(texts: dict, file: str, line: int) -> str:
    text = texts.get(file)
    if text is None:
        try:
            lines = pathlib.Path(file).read_text(encoding='utf-8', errors='replace').split('\n')
        except OSError:
            return ''
        texts[file] = text = HeaderText(file, lines)
    return text.lines[line - 1] if 0 < line <= len(text.lines) else ''


def macro_at(texts: dict, location: dict, file: str, line: int) -> str:
    """The macro whose expansion a declaration comes from: the identifier at its expansion's column."""
    column = (location.get('expansionLoc') or {}).get('col')
    text = source_line(texts, file, line)
    if column and 0 < column <= len(text):
        match = re.match(r'[A-Za-z_][A-Za-z0-9_]*', text[column - 1:])
        if match:
            return match.group(0)
    match = re.search(r'\b([A-Z_][A-Z0-9_]{2,})\s*\(', text)
    return match.group(1) if match else ''


def declaration_rows(dump_text: str, texts: dict, canonical) -> list:
    """Rows of the declarations of one variant's umbrella: names declared at several sites, tags
    introduced by use, nested tag definitions, declarations made by a macro's expansion (and
    several from one expansion), and declaration kinds the model does not read."""
    rows = []
    built = model_module.Model()
    expansions: dict[tuple, list] = collections.defaultdict(list)
    known = model_module.C_KINDS | model_module.OBJC_KINDS
    for node, file, line in ast_stream.iter_located(dump_text, lambda kind, name: True):
        file = canonical(file)
        kind = node.get('kind', '')
        name = node.get('name', '')
        label = fragments.label(file)
        if node.get('isImplicit'):
            continue
        if kind not in known:
            rows.append(('decl-kind-' + kind if kind in OTHER_DECL_KINDS else 'unclassified', label, line, name or kind, kind))
            continue
        location = node.get('loc') or {}
        if 'expansionLoc' in location:
            macro = macro_at(texts, location, file, line)
            rows.append(('decl-from-macro', label, line, macro, '%s %s' % (kind, name)))
            column = (location.get('expansionLoc') or {}).get('col', 0)
            expansions[(file, line, column, macro)].append('%s %s' % (kind, name))
        if kind in ('RecordDecl', 'CXXRecordDecl', 'EnumDecl') and name and not node.get('completeDefinition') \
                and not (kind == 'EnumDecl' and (node.get('inner') or node.get('fixedUnderlyingType'))):
            explicit = EXPLICIT_TAG.match(source_line(texts, file, line))
            if not (explicit and explicit.group(2) == name):
                rows.append(('tag-by-use', label, line, name, kind))
        if kind in ('RecordDecl', 'CXXRecordDecl') and node.get('completeDefinition'):
            record = model_module.Record(node, file)
            for nested in record.nested_definitions():
                rows.append(('nested-tag', label, line, nested.name or '(anonymous)', record.name or '(anonymous)'))
        if kind == 'EnumDecl' and node.get('fixedUnderlyingType'):
            rows.append(('enum-fixed-type' if node.get('inner') else 'enum-opaque', label, line, name, ''))
        built.add(node, file, line)
    for (file, line, column, macro), declared in sorted(expansions.items()):
        if len(declared) > 1:
            rows.append(('one-expansion-several-decls', fragments.label(file), line, macro, '; '.join(declared)))
    for (kind, key), sites in sorted(built.sites.items()):
        places = sorted({(file, line) for file, line, _, _ in sites})
        if len(places) < 2:
            continue
        signatures = {signature for _, _, signature, _ in sites}
        if kind.startswith('fwd-'):
            name = 'multi-site-forward'
        elif kind in ('record', 'enum'):
            name = 'multi-site-definition'
        else:
            name = 'multi-site-%s-%s' % (kind, 'same' if len(signatures) == 1 else 'differ')
        for file, line in places:
            rows.append((name, fragments.label(file), line, '%s %s' % (kind, key), ''))
    for (container, key), nodes in sorted(built.objc_nodes.items()):
        places = sorted({(file, line) for file, line, _ in nodes})
        if len(places) > 1:
            for file, line in places:
                rows.append(('multi-site-objc-' + container, fragments.label(file), line, key, ''))
    return rows


# --- the run -----------------------------------------------------------------------------------------------
def listing_of(run_, arch: str, language: str, header: str, number: int):
    """One canonical listing of a header alone (`-E -dD -dI`), or None where it does not
    preprocess. `number` names the unit (the listings run four at a time)."""
    stem = 'census-listing-%s-%s-%d' % (arch, language, number)
    source, out = run_.work / (stem + '.mm'), run_.work / (stem + '.txt')
    source.write_text('#include <%s>\n' % header, encoding='utf-8')
    try:
        probes.run([run_.toolchain.clangxx] + run_.toolchain.compile_flags(arch, language) +
                   ['-E', '-dD', '-dI', str(source)], stdout_path=out)
        raw = fragments.parse_listing(out.read_text(encoding='utf-8', errors='replace'))
    except probes.ProbeError:
        return None
    finally:
        source.unlink()
        if out.exists():
            out.unlink()
    return fragments.canonical_listing(raw, run_.canonical)


def predefined(run_, variant: tuple) -> dict:
    output = probes.run([run_.toolchain.clangxx] + run_.toolchain.compile_flags(*variant) + ['-E', '-dM', '/dev/null']).stdout
    found = {}
    for line in output.decode('utf-8', 'replace').splitlines():
        match = re.match(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?\s*(.*)$', line)
        if match:
            found[match.group(1)] = match.group(3)
    return found


def census(root: pathlib.Path, work: pathlib.Path, sdk: str, log=print) -> Census:
    run_ = generate.Run(root, work, sdk)
    asked = sorted(set(run_.headers_asked) - generate.RESOURCE_HEADERS)
    existing = probes.existing_headers(run_.sdk, asked)
    headers = {'objc': probes.self_contained(run_.toolchain, existing, work, 'objc')}
    headers['plain'] = probes.self_contained(run_.toolchain, headers['objc'], work, 'plain')
    headers['c'] = probes.self_contained(run_.toolchain, headers['plain'], work, 'c')
    headers['objc-c'] = probes.self_contained(run_.toolchain, headers['objc'], work, 'objc-c')
    umbrellas = {}
    for language in LANGUAGES:
        path = work / ('census-umbrella-%s.h' % language)
        plain = {'objc': headers['plain'], 'objc-c': headers['c']}.get(language, headers[language])
        path.write_text(probes.umbrella_text(headers[language], plain), encoding='utf-8')
        umbrellas[language] = path
    result = Census()
    texts: dict[str, HeaderText] = {}
    defined_values: dict[str, dict] = collections.defaultdict(dict)
    entered_in: dict[str, set] = collections.defaultdict(set)
    edges: dict[str, set] = collections.defaultdict(set)
    per_variant = {}
    predefined_names: set = set()
    for variant in VARIANTS:
        arch, language = variant
        name = variant_name(variant)
        log('census: %s: %d headers' % (name, len(headers[language])))
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            found = list(pool.map(lambda entry: (entry[1], listing_of(run_, arch, language, entry[1], entry[0])),
                                  enumerate(headers[language])))
        listings = {}
        for header, listing in found:
            if listing is None:
                result.add('header-unreadable', header, 0, header, '', [name])
            else:
                listings[header] = listing
        umbrella = listing_of(run_, arch, language, str(umbrellas[language]), len(headers[language]))
        graph = fragments.build_graph(listings, run_.locate, run_.canonical)
        for note in graph.notes:
            result.add('graph-note', '', 0, note.split(':')[0], note, [name])
        for file in set(graph.includes) | set(umbrella.enter_seq if umbrella else ()):
            entered_in[file].add(name)
            if file not in texts and not file.startswith('<'):
                try:
                    texts[file] = HeaderText(file, pathlib.Path(file).read_text(encoding='utf-8', errors='replace').split('\n'))
                except OSError:
                    result.add('header-unreadable', fragments.label(file), 0, '', '', [name])
            for _, target in graph.includes.get(file, []):
                edges[file].add(target)
        values = predefined(run_, variant)
        predefined_names |= set(values)
        for macro, value in values.items():
            defined_values[macro][name] = value
        if umbrella is not None:
            for macro, digest in umbrella.final.items():
                if macro not in values:
                    defined_values[macro][name] = ' '.join(umbrella.bodies.get(digest, ('', ''))).strip()
        try:
            dump = probes.ast_dump(run_.toolchain, arch, language, umbrellas[language], work / 'census-ast.json')
            dump_text = dump.read_text(encoding='utf-8', errors='replace')
            dump.unlink()
            # The declarations now, one variant's dump at a time (a dump is large).
            for row in declaration_rows(dump_text, texts, run_.canonical):
                result.add(*row, variants=[name])
            del dump_text
        except probes.ProbeError as error:
            result.add('umbrella-unreadable', language, 0, name, str(error)[-400:], [name])
        per_variant[variant] = (graph, umbrella)
        log('census: %s: %d files read' % (name, len(graph.includes)))
    # Only the headers the graphs enter (declaration_rows read others' lines for their text).
    texts = {path: text for path, text in texts.items() if path in entered_in}
    index = Index(texts, predefined_names)
    path_of = {fragments.label(path): path for path in texts}
    for kind, file, line, name, detail in text_rows(texts, index) + cycle_rows(edges):
        result.add(kind, file, line, name, detail, entered_in.get(path_of.get(file, ''), ()))
    for variant, (graph, umbrella) in per_variant.items():
        if umbrella is not None:
            for row in reading_rows(graph, umbrella, texts, index):
                result.add(*row, variants=[variant_name(variant)])
        per_variant[variant] = None
    # The configuration: every macro a condition tests that is ours by configuration, its value per variant.
    tested = set()
    for text in texts.values():
        for block in text.blocks:
            tested |= expression_macros(block[3])[0] if block[2] == 'if' else {block[3]}
    for macro in sorted(tested | set(generate.FEATURE_MACROS)):
        if macro in predefined_names or CONFIG_PATTERN.match(macro):
            result.config[macro] = {variant_name(variant): defined_values.get(macro, {}).get(variant_name(variant))
                                    for variant in VARIANTS}
    for variant in VARIANTS:
        for macro, value in probes.feature_values(run_.toolchain, variant[0], variant[1], work,
                                                  [item for item in generate.FEATURE_MACROS if '(' in item]).items():
            result.config.setdefault(macro, {})[variant_name(variant)] = value
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--root', default=str(HERE.parents[1]))
    parser.add_argument('--out', required=True)
    parser.add_argument('--work', default='')
    parser.add_argument('--sdk', default='')
    arguments = parser.parse_args()
    root = pathlib.Path(arguments.root).resolve()
    out = pathlib.Path(arguments.out)
    out.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(arguments.work) if arguments.work else pathlib.Path(tempfile.mkdtemp(prefix='stxmac-census-'))
    work.mkdir(parents=True, exist_ok=True)
    pin = json.loads((HERE / 'PIN.json').read_text(encoding='utf-8'))
    result = census(root, work, arguments.sdk or pin['sdk'])
    (out / 'census.json').write_text(json.dumps(result.document(), indent=1, sort_keys=True) + '\n', encoding='utf-8')
    (out / 'census_summary.txt').write_text(result.summary(), encoding='utf-8')
    print('census: %d rows in %d classes, %d unclassified; %s' % (
        len(result.rows), len(result.counts()), result.counts().get('unclassified', 0), out / 'census_summary.txt'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
