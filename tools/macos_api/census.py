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
- census_summary.txt: the count of each class, its family (F1-F14 of
  projects desks/coordinator/queue/macos-census-rules.md) and the rule that covers it, or
  "uncovered"; every uncovered row; sections QA-QF; ten examples of each class. Names and
  file:line only (no header text).

The census reads what generate.py reads (its Run: the headers, the umbrella, the toolchain) and
uses fragments.py's readers (listings, the include graph, the directive reader); it decides
nothing about the generated text.
"""

import argparse
import collections
import concurrent.futures
import itertools
import json
import pathlib
import re
import sys
import tempfile
from typing import Callable, Iterable, Optional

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
# Pragmas whose effect reaches the declarations clang shows (layout, attributes, nullability, asm
# labels): the AST carries it. The rest change no declaration (mark, diagnostics, and pragmas of
# other compilers that clang ignores: CodeWarrior's enumsalwaysint, MSVC's warning).
PRAGMAS_THROUGH_AST = {'pack', 'options', 'clang assume_nonnull', 'clang attribute', 'redefine_extname', 'weak',
                       'clang arc_cf_code_audited', 'clang section', 'GCC visibility'}
PRAGMAS_INERT = {'mark', 'clang diagnostic', 'GCC diagnostic', 'clang system_header', 'GCC system_header',
                 'clang optimize', 'clang final', 'clang deprecated', 'clang restrict_expansion',
                 'clang max_tokens_here', 'clang module', 'clang __debug', 'GCC push_options', 'GCC pop_options'}
# `#pragma unused(x)` names a parameter inside a function body (os/trace.h's inline function).
PRAGMAS_NO_EFFECT = {'enumsalwaysint', 'warning', 'unused'}
# Pragmas that change what a reading sees when one reaches them: by what reaches them, `-inactive`
# (no variant can reach it) or `-possible`. GCC poison makes names unusable, GCC error and
# warning are diagnostics, map renames a symbol (z/OS).
PRAGMAS_BY_REACH = {'GCC poison', 'GCC error', 'GCC warning', 'GCC dependency', 'map'}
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
        # The macros conditions test that no header defines (Q6: fixed at undefined), the compiler
        # tests and __has_include per variant (Q2), and the SDK read.
        self.undefined: set = set()
        self.tests: dict[str, dict] = {}
        self.sdk = ''
        # (title, lines) for the summary: QA-QF.
        self.sections: list[tuple] = []

    def add(self, kind: str, file: str, line: int, name: str = '', detail: str = '',
            variants: Iterable[str] = ()) -> None:
        row = self.rows.setdefault((kind, file, line, name), {'detail': detail, 'variants': set()})
        if detail and not row['detail']:
            row['detail'] = detail
        row['variants'].update(variants)

    def counts(self) -> dict:
        return dict(sorted(collections.Counter(key[0] for key in self.rows).items()))

    def document(self) -> dict:
        rows = []
        for (kind, file, line, name), row in sorted(self.rows.items()):
            family, rule = rule_of(kind) or ('uncovered', '')
            rows.append({'class': kind, 'file': file, 'line': line, 'name': name, 'detail': row['detail'],
                         'variants': sorted(row['variants']), 'family': family, 'rule': rule})
        return {'rows': rows, 'config': self.config, 'counts': self.counts(), 'undefined': sorted(self.undefined),
                'tests': self.tests, 'sdk': self.sdk}

    def summary(self) -> str:
        by_class: dict[str, list] = collections.defaultdict(list)
        for kind, file, line, name in sorted(self.rows):
            by_class[kind].append((name, file, line))
        uncovered = [kind for kind in by_class if rule_of(kind) is None]
        lines = ['# tools/macos_api/census.py: rows per class, their family and rule (names and file:line only).',
                 '%d rows, %d classes; unclassified: %d; uncovered: %d rows in %d classes' % (
                     len(self.rows), len(by_class), len(by_class.get('unclassified', [])),
                     sum(len(by_class[kind]) for kind in uncovered), len(uncovered)),
                 '', '## Classes: count, family, rule']
        order = sorted(by_class, key=lambda item: ((rule_of(item) or ('~',))[0], -len(by_class[item]), item))
        for kind in order:
            family, rule = rule_of(kind) or ('uncovered', '')
            lines.append('%s: %d  %s%s' % (kind, len(by_class[kind]), family, ' ' + rule if rule else ''))
        lines += ['', '## Uncovered rows (every one)']
        for kind in sorted(uncovered):
            for name, file, line in by_class[kind]:
                lines.append('  %s %s %s:%d' % (kind, name or '-', file, line))
        for title, body in self.sections:
            lines += ['', '## ' + title] + ['  ' + item for item in body]
        lines += ['', '## Examples: ten per class']
        for kind in order:
            lines.append('%s: %d' % (kind, len(by_class[kind])))
            for name, file, line in by_class[kind][:10]:
                lines.append('  %s %s:%d' % (name or '-', file, line))
        return '\n'.join(lines) + '\n'


# --- the rules (macos-census-rules.md, as ruled 2026-12-24) -------------------------------------------------
CONDITION_CLASS = re.compile(r'^cond-(defined|value|compound)(-elif)?-(.+?)(-nested)?$')
DIFF_CLASS = re.compile(r'^diff-(include|define|line)-(.+)$')
FIXED_CATEGORIES = {'config', 'constant', 'has-include', 'self'}
RULES = {
    'include-guard': ('F2', 'the guard becomes the fragment guard'),
    'pragma-once': ('F2', 'the guard becomes the fragment guard'),
    'guard-tested-elsewhere': ('F2', 'the guard macro is defined at its SDK line'),
    'once-block': ('F3', "written as the SDK's block"),
    'once-macro-shared': ('F3', "written as the SDK's block; exclusive by the once rule"),
    'setting-default': ('F5', 'a setting: fixed at its default'),
    'undef': ('F6', 'written at its line'),
    'undef-redefine': ('F6', 'written at its line, then the redefinition'),
    'macro-site-inactive': ('F1', 'no reading of any variant reaches it'),
    'macro-multi-site-exclusive': ('F7', 'no two sites with different bodies in one reading'),
    'macro-multi-site-same': ('F7', 'the same body at every site'),
    'macro-multi-site-differ-own-ifndef': ('F7', 'under its own #ifndef'),
    'macro-multi-site-differ-after-undef': ('F7', 'after an #undef'),
    'macro-multi-site-compiler-meets-sdk': ('F7', "reproduced as is: our fragment the SDK's, clang's header our compiler's"),
    'macro-multi-site-compiler-internal': ('F7', "both clang's headers, never emitted"),
    'indirect-only': ('F4', "the SDK's #ifndef, our own #error naming the header to include; reach only through "
                            "includers that define the macro first"),
    'macro-multi-site-differ-single-open': ('F7', 'the one unprotected definition; the others are protected'),
    'import': ('F11', 'an include; our guard reads it once'),
    'include-conditional': ('F11', 'its condition by F1, F4 or F5'),
    'include-next': ('F11', "reaches the SDK's fragment"),
    'include-cycle': ('F11', "broken where the SDK's guards break it"),
    'resource-need-selection': ('F11', 'clang declares what the __need_ selection asks'),
    'include-need-selection': ('F11', "the SDK's __need_ defines written before the include"),
    'include-computed-undefined': ('F11', 'its macro is undefined (Q6): inert'),
    'pragma-no-effect': ('F12', 'changes no declaration'),
    'diagnostic-error-inactive': ('F12', 'no variant reaches it (Q8)'),
    'diagnostic-warning-inactive': ('F12', 'no variant reaches it (Q8)'),
    'diagnostic-warning-possible': ('F12', 'not reproduced; a report line (Q8)'),
    'ident': ('F12', 'changes no declaration'),
    'decl-from-macro': ('F9', "written at the expansion's line"),
    'one-expansion-several-decls': ('F9', "written at the expansion's line, in the dump's order"),
    'enum-fixed-type': ('F9', 'complete at its opaque declaration'),
    'enum-opaque': ('F9', 'complete at its opaque declaration'),
    'tag-by-use': ('F10', 'declared at its first mention'),
    'nested-tag': ('F10', 'written before its enclosing record'),
    'multi-site-forward': ('F8', 'repeats at every site'),
    'multi-site-function-same': ('F8', 'repeats at every site'),
    'multi-site-variable-same': ('F8', 'repeats at every site'),
    'multi-site-typedef-same': ('F8', 'repeats at every site'),
    'multi-site-function-differ': ('F8', 'declarations, inline definitions only where no library exports (Q7)'),
    'decl-kind-EmptyDecl': ('F13', 'inert'),
    'decl-kind-StaticAssertDecl': ('F13', 'inert'),
    'graph-include-set-differs': ('F14', 'an include read in one order and not another: 2a/F4'),
    'diff-include-already-read': ('F14', 'ruling 2a: always emitted'),
}


def rule_of(kind: str) -> Optional[tuple]:
    """(family, rule) that covers a class, or None: uncovered."""
    if kind in RULES:
        return RULES[kind]
    if kind.startswith('multi-site-objc-'):
        return ('F8', 'defined once, at its @end; other nodes forward declarations')
    if kind.startswith('pragma-'):
        head = kind[len('pragma-'):]
        through = {item.replace(' ', '-').replace('_', '-') for item in PRAGMAS_THROUGH_AST}
        inert = {item.replace(' ', '-').replace('_', '-') for item in PRAGMAS_INERT}
        if head.endswith('-inactive'):
            return ('F12', 'no variant reaches it')
        if head in through:
            return ('F12', 'reaches us through the AST; the layout check proves it')
        if head in inert:
            return ('F12', 'changes no declaration')
        return None
    match = CONDITION_CLASS.match(kind)
    if match:
        categories = set(match.group(3).split('+'))
        if categories <= FIXED_CATEGORIES:
            return ('F1', 'evaluated per variant')
        if categories <= FIXED_CATEGORIES | {'same', 'undefined'}:
            return ('F5', 'fixed (same header, or undefined: Q6)')
        if match.group(1) != 'compound' and not match.group(2):
            return ('F4', "F4b: the SDK's single directive, every definition at its line")
        return ('F4', 'F4c: folded, then written verbatim; every macro at its SDK site (Q5)')
    match = DIFF_CLASS.match(kind)
    if match:
        reason = match.group(2)
        single = {'single-config': ('F1', 'evaluated per variant'), 'single-self': ('F1', 'evaluated per variant'),
                  'single-guard': ('F4', 'F4b (ruling 2b)'), 'single-cross': ('F4', 'F4b (ruling 2b)'),
                  'single-once': ('F3', "the SDK's block"), 'single-same': ('F5', 'fixed'),
                  'single-undefined': ('F5', 'fixed (Q6)'), 'compound': ('F4', 'F4c verbatim'),
                  'nested': ('F4', 'every enclosing directive written by F1-F5')}
        return single.get(reason)
    return None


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
        # {(start, end): [(line, kind, expression)]}: each block's branches, its #if first, then
        # every #elif and its #else.
        self.branches: dict[tuple, list] = {}
        stack = []
        for number, text in self.directives:
            match = fragments.CONDITIONAL.match(text)
            if not match:
                continue
            kind, expression = match.group(1), match.group(2).strip()
            if kind in ('if', 'ifdef', 'ifndef'):
                stack.append((number, [(number, kind, expression)]))
            elif stack and kind == 'endif':
                start, branches = stack.pop()
                self.branches[(start, number)] = branches
            elif stack:
                stack[-1][1].append((number, kind, expression))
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

    def branch_of(self, block: list, line: int) -> int:
        return sum(1 for start, _, _ in self.branches.get((block[0], block[1]), []) if start < line) - 1

    def exclusive(self, first: int, second: int) -> bool:
        """Whether two lines lie in different branches of one #if chain."""
        return any(block[0] < first < block[1] and block[0] < second < block[1] and
                   self.branch_of(block, first) != self.branch_of(block, second) for block in self.blocks)

    def holds_only(self, block: list, macro: str) -> bool:
        """Whether a block's text is only definitions of `macro` (with continuations), blank lines
        and comments: a setting's default (ConditionalMacros.h's `#ifndef TYPE_LONGLONG`)."""
        if block[4] is not None or block[5]:
            return False
        continued, comment = False, False
        for text in self.lines[block[0]:block[1] - 1]:
            stripped = text.strip()
            if continued:
                continued = stripped.endswith('\\')
                continue
            if comment:
                comment = '*/' not in stripped
                continue
            if not stripped or stripped.startswith('//'):
                continue
            if stripped.startswith('/*'):
                comment = '*/' not in stripped
                continue
            match = re.match(r'^#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)', stripped)
            if not match or match.group(1) != macro:
                return False
            continued = stripped.endswith('\\')
        return True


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
    a condition tests.

    `includes` ({file: {(line, target)}}) and `defines` ({file: {line}}) are what every variant's
    reading of a file shows (their intersection over the variants that enter it); with them a
    macro is `self` at a line when the header's own earlier includes always reach a header that
    always defines it (i386/_mcontext.h's `_STRUCT_X86_AVX512_STATE32`, from i386/_structs.h),
    so its value there is fixed in every order. Without them (tests from text alone), every
    text definition counts and no include is known."""

    def __init__(self, texts: dict, predefined: set, includes: Optional[dict] = None,
                 defines: Optional[dict] = None) -> None:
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
                if macro and not text.holds_only(block, macro):
                    self.once[macro].add(path)
        # {macro: {file}}: the files that define it in every reading: a definition every variant's
        # reading shows, under configuration only (or its own once-block).
        self.firm: dict[str, set] = collections.defaultdict(set)
        for path, text in texts.items():
            shown = None if defines is None else defines.get(path, set())
            for line, name, _ in text.defines:
                if (shown is None or line in shown) and self.configured_only(text, line, name):
                    self.firm[name].add(path)
        # {file: [(line, target)]}: includes that every reading takes, under configuration only or
        # under `#ifndef G` of the target's own guard (skipped only when the target was read).
        self.edges: dict[str, list] = {}
        for path, found in (includes or {}).items():
            text = texts.get(path)
            if text is None:
                continue
            self.edges[path] = sorted((line, target) for line, target in found if self.firm_include(text, line, target))
        self.closure = closures({path: {target for _, target in edges} for path, edges in self.edges.items()})
        self.cache: dict[tuple, str] = {}
        # {variant: {macro or normalized compiler test: value, None when undefined}} (set_values),
        # and the variants in which no listing failed.
        self.values: dict[str, dict] = {}
        self.readable: set = set()
        self.fixed_cache: dict[tuple, bool] = {}

    def set_values(self, values: dict, readable: Iterable[str]) -> None:
        self.values = values
        self.readable = set(readable)

    def path(self, text: 'HeaderText', line: int) -> list:
        """The conditions that hold at a line: (expression, kind, must hold) for each branch taken
        to reach it, outermost first (the include guard left out)."""
        found = []
        for block in text.around(line):
            branches = text.branches.get((block[0], block[1]), [(block[0], block[2], block[3])])
            taken = max(index for index, branch in enumerate(branches) if branch[0] < line)
            for index, (_, kind, expression) in enumerate(branches[:taken + 1]):
                if kind != 'else':
                    found.append((expression, kind, index == taken))
        return found

    def path_fixed(self, text: 'HeaderText', line: int, depth: int = 0) -> bool:
        """Whether every macro the conditions around a line name reads alike in every order: our
        configuration, compiler tests, a macro no header defines (Q6), one the header's own
        includes reach (`self`), or one this header alone defines, each of whose definitions before
        the line is itself at a fixed place."""
        key = (text.path, line)
        if key in self.fixed_cache:
            return self.fixed_cache[key]
        self.fixed_cache[key] = False  # a cycle through the same line is not fixed
        result = True
        for expression, kind, _ in self.path(text, line):
            names = expression_macros(expression)[0] if kind in ('if', 'elif') else {expression}
            for name in names:
                category = self.category(name, text.path, line)
                if category in ('config', 'self', 'undefined'):
                    continue
                if category == 'same' and depth < 6 and all(
                        self.path_fixed(text, at, depth + 1) for at, defined, _ in text.defines if defined == name and at < line):
                    continue
                result = False
                break
            if not result:
                break
        self.fixed_cache[key] = result
        return result

    def value_options(self, name: str, text: 'HeaderText', line: int) -> list:
        """What a macro that is not our configuration can be at a line: None (undefined), one of the
        integers the SDK defines it to, or DEFINED (defined to anything else: its value unknown)."""
        category = self.category(name, text.path, line)
        if category == 'undefined':
            return [None]
        bodies = {body.strip() for path in self.defined_in.get(name, ()) for at, defined, body in self.texts[path].defines
                  if defined == name}
        options = [] if category == 'self' else [None]
        for body in sorted(bodies):
            number = re.fullmatch(r'\(?\s*(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\s*\)?', body)
            if not number:
                value = DEFINED
            else:
                digits = number.group(1)
                value = int(digits, 16) if digits[1:2] in ('x', 'X') else \
                    int(digits, 8) if digits.startswith('0') and len(digits) > 1 else int(digits)
            if value not in options:
                options.append(value)
        return options

    def config_value(self, name: str, variant: str, depth: int = 0) -> Optional[int]:
        value = self.values.get(variant, {}).get(name)
        if value is None:
            return None
        tokens = self.tokens(value, None, None, variant, {}, depth + 1)
        return evaluate(tokens) if tokens else 0

    def tokens(self, expression: str, text: Optional['HeaderText'], line: Optional[int], variant: str,
               assignment: dict, depth: int = 0) -> list:
        """The expression's tokens with every identifier, `defined` and compiler test replaced by its value."""
        if depth > 8:
            raise Unknown('depth')
        expression = re.sub(r'/\*.*?\*/|//.*$', ' ', expression)

        def defined(match) -> str:
            name = match.group(1) or match.group(2)
            if ALWAYS_DEFINED.match(name):
                return ' 1 '
            return ' %d ' % int(self.lookup(name, text, line, variant, assignment, defined=True) is not None)

        expression = re.sub(r'\bdefined\s*(?:\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)|([A-Za-z_][A-Za-z0-9_]*))', defined, expression)

        def test(match) -> str:
            key = re.sub(r'\s+', '', match.group(0))
            value = self.values.get(variant, {}).get(key)
            if value is None or not re.fullmatch(r'\d+', value):
                raise Unknown(key)
            return ' %s ' % value

        expression = HAS_INCLUDE.sub(test, COMPILER_TESTS.sub(test, expression))
        found = []
        position = 0
        while position < len(expression):
            if expression[position:].strip() == '':
                break
            match = TOKEN.match(expression, position)
            if not match:
                raise Unknown(expression[position:position + 8])
            position = match.end()
            if match.group(1):
                digits = match.group(1)
                found.append(int(digits, 16) if digits[1:2] in ('x', 'X') else int(digits, 8) if digits.startswith('0') and
                             len(digits) > 1 else int(digits))
            elif match.group(2):
                value = self.lookup(match.group(2), text, line, variant, assignment, depth=depth)
                if value == DEFINED:
                    raise Unknown(match.group(2))
                found.append(0 if value is None else value)
            else:
                found.append(match.group(3))
        return found

    def lookup(self, name: str, text, line, variant: str, assignment: dict, defined: bool = False, depth: int = 0):
        if name in self.predefined or CONFIG_PATTERN.match(name) or text is None:
            if self.values.get(variant, {}).get(name) is None:
                return None
            return 1 if defined else self.config_value(name, variant, depth)
        if name not in assignment:
            raise Unknown(name)
        return assignment[name]

    def reaches(self, text: 'HeaderText', line: int, variants: Optional[Iterable[str]], error: bool) -> bool:
        """reachable, and for an error (#error, `#pragma GCC error`) also: not where its conditions
        are fixed and every variant that reads the header read it with no listing failing (an
        error reached fails the listing; fixed conditions are reached alike in every order)."""
        if error and variants is not None and set(variants) <= self.readable and self.path_fixed(text, line):
            return False
        return self.reachable(text, line, variants)

    def reachable(self, text: 'HeaderText', line: int, variants: Optional[Iterable[str]]) -> bool:
        """Whether any reading of a variant can reach a line. Unreachable: in no variant can the
        conditions around it all hold, whatever the macros that are not our configuration are
        (undefined, or any integer the SDK defines them to); or the conditions are fixed and the
        variant read the header with no listing failing (an #error reached there fails it)."""
        variants = sorted(self.values) if variants is None else sorted(variants)
        if not variants:
            return True
        conditions = self.path(text, line)
        if not conditions:
            return True
        names = set()
        for expression, kind, _ in conditions:
            names |= (expression_macros(expression)[0] if kind in ('if', 'elif') else {expression})
        free = sorted(name for name in names if not (name in self.predefined or CONFIG_PATTERN.match(name)))
        for variant in variants:
            if variant not in self.values:
                return True
            try:
                choices = [self.value_options(name, text, line) for name in free]
            except Unknown:
                return True
            count = 1
            for options in choices:
                count *= len(options)
            if count > 256:
                return True
            for combination in itertools.product(*choices):
                assignment = dict(zip(free, combination))
                try:
                    holds = True
                    for expression, kind, must in conditions:
                        if kind in ('ifdef', 'elifdef', 'ifndef', 'elifndef'):
                            truth = assignment.get(expression) is not None if expression in assignment else \
                                bool(ALWAYS_DEFINED.match(expression)) or \
                                self.lookup(expression, None, None, variant, {}, defined=True) is not None
                            if kind in ('ifndef', 'elifndef'):
                                truth = not truth
                        else:
                            truth = bool(evaluate(self.tokens(expression, text, line, variant, assignment)))
                        if truth != must:
                            holds = False
                            break
                except Unknown:
                    return True
                if holds:
                    return True
        return False

    def configured_only(self, text: 'HeaderText', line: int, once: str = '') -> bool:
        """Whether every block around a line tests configuration only (the include guard left out,
        and the line's own once-block of `once`)."""
        for block in text.around(line):
            if once and once_macro(text, block) == once:
                continue
            if not self.configured_only_block(block, text):
                return False
        return True

    def firm_include(self, text: 'HeaderText', line: int, target: str) -> bool:
        for block in text.around(line):
            condition = fragments.single_condition(block, line)
            if condition and condition[0] == 'ifndef' and self.guards.get(condition[1]) == target:
                continue
            if not self.configured_only_block(block, text):
                return False
        return True

    def configured_only_block(self, block: list, text: 'HeaderText') -> bool:
        for _, kind, expression in text.branches.get((block[0], block[1]), [(block[0], block[2], block[3])]):
            if kind == 'else':
                continue
            names = expression_macros(expression)[0] if kind in ('if', 'elif') else {expression}
            if any(not (name in self.predefined or CONFIG_PATTERN.match(name)) for name in names):
                return False
        return True

    def reached(self, macro: str, path: str, line: int) -> bool:
        """Whether the header's includes before `line` always reach a header that always defines `macro`."""
        holders = self.firm.get(macro, set()) - {path}
        if not holders:
            return False
        return any(holders & self.closure.get(target, {target}) for at, target in self.edges.get(path, ()) if at < line)

    def category(self, macro: str, path: str, line: int = 0) -> str:
        key = (macro, path, line)
        if key not in self.cache:
            self.cache[key] = self.categorize(macro, path, line)
        return self.cache[key]

    def categorize(self, macro: str, path: str, line: int) -> str:
        if macro in self.predefined or CONFIG_PATTERN.match(macro):
            return 'config'
        if line and self.reached(macro, path, line):
            return 'self'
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


# --- reaching a line: the #if conditions around it, evaluated ------------------------------------------
class Unknown(Exception):
    """An #if expression this evaluator cannot decide (then the line counts as reachable)."""


# A macro defined to something that is no integer: `defined` holds, its value is unknown.
DEFINED = 'defined'
def f7_verdicts(live: list, meet: Callable, protected: Callable) -> tuple:
    """F7, the one rule the census and the generator (fragments.repeat_failures) both apply to a
    macro's sites: ({site: verdict}, [conflicting pairs]). A site is (file, line, body, ...);
    `meet(a, b)` whether one reading reads both, `protected(site)` 'own-ifndef', 'after-undef' or
    ''. Verdicts: 'same' (one body at every site), 'exclusive' (no two sites with different bodies
    meet), 'differ-own-ifndef', 'differ-after-undef', 'differ-single-open' (unprotected, but every
    site with another body it meets is protected): covered; 'differ-open' (two unprotected sites
    with different bodies meet): not covered."""
    differing = [(first, second) for position, first in enumerate(live) for second in live[position + 1:]
                 if first[2] != second[2] and meet(first, second)]
    open_ = {entry for pair in differing for entry in pair if not protected(entry)}
    conflicts = [pair for pair in differing if pair[0] in open_ and pair[1] in open_]
    verdicts = {}
    for entry in live:
        if len({each[2] for each in live}) == 1:
            verdicts[entry] = 'same'
        elif not differing:
            verdicts[entry] = 'exclusive'
        elif protected(entry):
            verdicts[entry] = 'differ-' + protected(entry)
        elif any(entry in pair for pair in conflicts):
            verdicts[entry] = 'differ-open'
        else:
            verdicts[entry] = 'differ-single-open'
    return verdicts, conflicts


ALWAYS_DEFINED = re.compile(r'^(__has_|__is_target_|__building_module$|__is_identifier$)')


TOKEN = re.compile(r'\s*(?:(0[xX][0-9a-fA-F]+|\d+)[uUlL]*|([A-Za-z_][A-Za-z0-9_]*)|(&&|\|\||==|!=|<=|>=|<<|>>|[-+*/%<>!~&|^()?:]))')
BINARY = [('||',), ('&&',), ('|',), ('^',), ('&',), ('==', '!='), ('<', '>', '<=', '>='), ('<<', '>>'), ('+', '-'),
          ('*', '/', '%')]


def evaluate(tokens: list) -> int:
    """The value of an #if expression whose identifiers are all replaced by numbers: C's operators
    and precedence, `?:` included."""
    position = [0]

    def peek():
        return tokens[position[0]] if position[0] < len(tokens) else None

    def take():
        position[0] += 1
        return tokens[position[0] - 1]

    def primary() -> int:
        token = take() if peek() is not None else None
        if token is None:
            raise Unknown('end')
        if isinstance(token, int):
            return token
        if token == '(':
            value = conditional()
            if take() != ')':
                raise Unknown(')')
            return value
        if token in ('!', '~', '-', '+'):
            value = primary()
            return {'!': int(not value), '~': ~value, '-': -value, '+': value}[token]
        raise Unknown(str(token))

    def binary(level: int) -> int:
        if level == len(BINARY):
            return primary()
        value = binary(level + 1)
        while peek() in BINARY[level]:
            operator = take()
            right = binary(level + 1)
            if operator in ('/', '%') and right == 0:
                raise Unknown('division by zero')
            value = {'||': lambda a, b: int(bool(a) or bool(b)), '&&': lambda a, b: int(bool(a) and bool(b)),
                     '|': lambda a, b: a | b, '^': lambda a, b: a ^ b, '&': lambda a, b: a & b,
                     '==': lambda a, b: int(a == b), '!=': lambda a, b: int(a != b), '<': lambda a, b: int(a < b),
                     '>': lambda a, b: int(a > b), '<=': lambda a, b: int(a <= b), '>=': lambda a, b: int(a >= b),
                     '<<': lambda a, b: a << b if 0 <= b < 128 else 0, '>>': lambda a, b: a >> b if 0 <= b < 128 else 0,
                     '+': lambda a, b: a + b, '-': lambda a, b: a - b, '*': lambda a, b: a * b,
                     '/': lambda a, b: int(a / b), '%': lambda a, b: a - b * int(a / b)}[operator](value, right)
        return value

    def conditional() -> int:
        value = binary(0)
        if peek() == '?':
            take()
            first = conditional()
            if take() != ':':
                raise Unknown(':')
            second = conditional()
            return first if value else second
        return value

    result = conditional()
    if peek() is not None:
        raise Unknown('trailing')
    return result


def closures(edges: dict) -> dict:
    """{file: every file it reaches, itself included}, by Tarjan's components in an iterative walk
    (a component's reach is its members' and every later component's)."""
    index_of, low, on_stack, stack, reach = {}, {}, set(), [], {}
    counter = 0
    for root in sorted(edges):
        if root in index_of:
            continue
        work = [(root, iter(sorted(edges.get(root, ()))))]
        index_of[root] = low[root] = counter
        counter += 1
        stack.append(root)
        on_stack.add(root)
        while work:
            node, children = work[-1]
            advanced = False
            for child in children:
                if child not in index_of:
                    index_of[child] = low[child] = counter
                    counter += 1
                    stack.append(child)
                    on_stack.add(child)
                    work.append((child, iter(sorted(edges.get(child, ())))))
                    advanced = True
                    break
                if child in on_stack:
                    low[node] = min(low[node], index_of[child])
            if advanced:
                continue
            work.pop()
            if work:
                low[work[-1][0]] = min(low[work[-1][0]], low[node])
            if low[node] == index_of[node]:
                component = []
                while True:
                    item = stack.pop()
                    on_stack.discard(item)
                    component.append(item)
                    if item == node:
                        break
                found = set(component)
                for item in component:
                    for child in edges.get(item, ()):
                        if child not in found:
                            found |= reach.get(child, {child})
                found = frozenset(found)
                for item in component:
                    reach[item] = found
    return reach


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


def text_rows(texts: dict, index: Index, active: Optional[dict] = None, entered: Optional[dict] = None,
              met: Optional[dict] = None) -> list:
    """(class, file, line, name, detail) of every construct in the headers' text. `active`
    ({variant: {(file, line)}}: the definitions any listing of the variant read), `entered`
    ({file: {variant}}) and `met` (meetings) place the multi-site macros' sites in readings
    (macro_site_rows); without them (tests) every site is in one reading."""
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
                    macro = target.split()[0] if target else ''
                    undefined = macro and index.category(macro, path, number) == 'undefined'
                    rows.append(('include-computed-undefined' if undefined else 'include-computed', label, number,
                                 macro, directive))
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
                head = ' '.join(words[:2]) if words[:1] in (['clang'], ['GCC']) else (words[0] if words else '')
                head = head.split('(')[0]
                if head in ('once',):
                    rows.append(('pragma-once', label, number, '', ''))
                elif head in ('push_macro', 'pop_macro'):
                    rows.append(('pragma-push-pop-macro', label, number, other.group(2), ''))
                elif head == 'pack':
                    rows.append(('pragma-pack', label, number, '', other.group(2)))
                elif head in PRAGMAS_THROUGH_AST or head in PRAGMAS_INERT:
                    rows.append(('pragma-' + head.replace(' ', '-').replace('_', '-'), label, number, '', ''))
                elif head in PRAGMAS_NO_EFFECT:
                    rows.append(('pragma-no-effect', label, number, head, ''))
                elif head in PRAGMAS_BY_REACH:
                    reach = 'possible' if index.reaches(text, number, entered.get(path) if entered else None,
                                                        head == 'GCC error') else 'inactive'
                    rows.append(('pragma-%s-%s' % (head.replace(' ', '-').replace('_', '-'), reach), label, number, head, ''))
                else:
                    rows.append(('unclassified', label, number, 'pragma ' + head, directive))
            elif word == 'error' and indirect_only(text, number, index):
                rows.append(('indirect-only', label, number, indirect_only(text, number, index), ''))
            elif word in ('error', 'warning'):
                reach = 'possible' if index.reaches(text, number, entered.get(path) if entered else None,
                                                    word == 'error') else 'inactive'
                rows.append(('diagnostic-%s-%s' % (word, reach), label, number, '', directive))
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
                if text.holds_only(block, macro):
                    rows.append(('setting-default', label, block[0], macro, ''))
                    continue
                shared = len(index.once.get(macro, ())) > 1
                rows.append(('once-macro-shared' if shared else 'once-block', label, block[0], macro, ''))
                continue
            names, tests, includes = expression_macros(block[3]) if block[2] == 'if' else ({block[3]}, set(), set())
            categories = {index.category(name, path, block[0]) for name in names}
            if tests:
                categories.add('config')
            if includes:
                categories.add('has-include')
            shape = expression_shape(block[2], block[3], block[5])
            outer = [each for each in text.around(block[0]) if each is not block]
            nested = any(category not in ('config', 'self') for each in outer
                         for category in {index.category(name, path, each[0])
                                          for name in (expression_macros(each[3])[0] if each[2] == 'if' else {each[3]})})
            kind = 'cond-%s-%s%s' % (shape, '+'.join(sorted(categories)) or 'constant',
                                     '-nested' if nested and categories - {'config', 'self'} else '')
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
    rows += macro_site_rows(texts, index, active, entered, met)
    return rows


def indirect_only(text: 'HeaderText', line: int, index: 'Index') -> str:
    """M when an #error stands alone in `#ifndef M` (no #else) and another header defines M: the
    SDK's indirect-only header, to be included only through the header that defines M first
    (dispatch/queue.h's `#ifndef __DISPATCH_INDIRECT__`, which dispatch/dispatch.h defines)."""
    around = text.around(line)
    if not around:
        return ''
    block = around[-1]
    condition = fragments.single_condition(block, line)
    if block[4] is not None or block[5] or condition is None or condition[0] != 'ifndef':
        return ''
    # Beside the #error only includes (dispatch's `#include <dispatch/base.h> // for HeaderDoc`),
    # comments and the message's continuation lines.
    directives = dict(text.directives)
    continued, comment = False, False
    for number in range(block[0] + 1, block[1]):
        stripped = text.lines[number - 1].strip()
        if continued:
            continued = stripped.endswith('\\')
            continue
        if comment:
            comment = '*/' not in stripped
            continue
        continued = stripped.endswith('\\')
        if not stripped or stripped.startswith('//'):
            continue
        if stripped.startswith('/*'):
            comment = '*/' not in stripped
            continue
        if number == line or (number in directives and INCLUDE_DIRECTIVE.match(directives[number])):
            continue
        return ''
    macro = condition[1]
    return macro if index.defined_in.get(macro, set()) - {text.path} else ''


def scope_end(text: 'HeaderText', line: int, name: str) -> Optional[int]:
    """The line of the #undef that ends a definition's life inside its own header, when no
    directive between them includes anything (clang's intrinsics headers undefine their
    __DEFAULT_FN_ATTRS at their end): None when the definition outlives the header."""
    after = [number for number, undone in text.undefs if undone == name and number > line]
    if not after:
        return None
    end = after[0]
    if any(line < number < end and INCLUDE_DIRECTIVE.match(directive) for number, directive in text.directives):
        return None
    return end


def macro_site_rows(texts: dict, index: Index, seen: Optional[dict], entered: Optional[dict],
                    met: Optional[dict] = None) -> list:
    """Every macro defined at more than one site (the guard's own definition left out), each site
    classed by what decides it:
    - inactive: no reading of any variant reaches it (reachable, below);
    - exclusive: no reading can reach two of its sites with different bodies (different branches
      of one #if chain, or different variants);
    - same: one body at every site;
    - differ-own-ifndef / differ-after-undef: under its own `#ifndef M`, or after an `#undef M`
      in its header that no definition between undoes;
    - differ-single-open: unprotected, but every site with another body it can meet is protected;
    - differ-met: a listing read it and another body with no #undef between (`met`: {macro:
      [(variant, listing, site, site)]});
    - differ-open: two unprotected sites with different bodies can both be reached in one variant,
      by an order no listing read.
    A site is reached in a variant when a listing of it read it (`seen`: {variant: {(file, line)}}),
    or when its header is read there, the conditions around it are not fixed (Index.path_fixed:
    fixed and never read means never reached) and they can hold (Index.reachable). Without
    `seen` (tests from text alone) every site is reached in one variant."""
    met = met or {}
    variants = sorted(seen) if seen is not None else ['']
    sites: dict[str, list] = collections.defaultdict(list)
    for path, text in texts.items():
        for line, name, body in text.defines:
            if text.guard and name == text.guard[2]:
                continue
            sites[name].append((path, line, body))
    rows = []
    for name, entries in sorted(sites.items()):
        if len({(path, line) for path, line, _ in entries}) < 2:
            continue
        where = {}
        for path, line, body in entries:
            text = texts[path]
            if seen is None:
                where[(path, line)] = {''}
                continue
            reached = set()
            for variant in variants:
                if (path, line) in seen[variant]:
                    reached.add(variant)
                elif entered is not None and variant not in entered.get(path, ()):
                    continue
                elif not index.path_fixed(text, line) and index.reachable(text, line, [variant]):
                    reached.add(variant)
            where[(path, line)] = reached
        live = [entry for entry in entries if where[(entry[0], entry[1])]]

        def meet(first: tuple, second: tuple) -> bool:
            if not where[(first[0], first[1])] & where[(second[0], second[1])]:
                return False
            if first[0] == second[0] and texts[first[0]].exclusive(first[1], second[1]):
                return False
            # Each lives only inside its own header and reads no other header meanwhile.
            if first[0] != second[0] and scope_end(texts[first[0]], first[1], name) and \
                    scope_end(texts[second[0]], second[1], name):
                return False
            return True

        def protected(entry: tuple) -> str:
            path, line, _ = entry
            text = texts[path]
            for block in text.around(line):
                if fragments.single_condition(block, line) == ('ifndef', name):
                    return 'own-ifndef'
            before = [number for number, undone in text.undefs if undone == name and number < line]
            if before and not any(name == defined and before[-1] < number < line and not text.exclusive(number, line)
                                  for number, defined, _ in text.defines):
                return 'after-undef'
            return ''

        verdicts, conflicts = f7_verdicts(live, meet, protected)
        observed = {frozenset((first, second)) for _, _, first, second in met.get(name, ())}
        for entry in entries:
            path, line, body = entry
            site = (path, line)
            if entry not in live:
                kind = 'macro-site-inactive'
            elif any(site in pair for pair in observed):
                kinds = {bool(fragments.resource_name(each[0])) for pair in observed if site in pair for each in pair}
                kind = 'macro-multi-site-compiler-meets-sdk' if kinds == {True, False} else 'macro-multi-site-differ-met'
            elif verdicts[entry] == 'differ-open':
                internal = all(fragments.resource_name(each[0]) for pair in conflicts if entry in pair for each in pair)
                kind = 'macro-multi-site-compiler-internal' if internal else 'macro-multi-site-differ-open'
            else:
                kind = 'macro-multi-site-' + verdicts[entry]
            detail = ''
            if kind == 'macro-multi-site-differ-open':
                others = sorted({'%s:%d' % (fragments.label(other[0]), other[1]) for pair in conflicts if entry in pair
                                 for other in pair if other is not entry})
                variants_here = sorted(set.union(*[where[(other[0], other[1])] & where[site] for pair in conflicts
                                                   if entry in pair for other in pair if other is not entry]))
                detail = 'meets %s in %s' % (' '.join(others), ','.join(variants_here))
            elif kind in ('macro-multi-site-differ-met', 'macro-multi-site-compiler-meets-sdk'):
                detail = 'read with %s' % '; '.join(sorted(
                    '%s:%d in %s (%s)' % (fragments.label(other[0]), other[1], listing, variant)
                    for variant, listing, first, second in met.get(name, ()) if site in (first, second)
                    for other in (first, second) if other != site))
            rows.append((kind, fragments.label(path), line, name, detail))
    return rows


def meetings(listing: fragments.Listing) -> dict:
    """{macro: [(site, site)]}: definitions with different bodies one listing read one after the
    other with no #undef between (a redefinition), in the order it read them (line_seq)."""
    events: dict[str, list] = collections.defaultdict(list)
    for file, found in listing.defines.items():
        if file.startswith('<'):
            continue
        order = listing.line_seq.get(file, {})
        for line, macro, digest in found:
            events[macro].append((order.get(line, 0), 1, digest, (file, line)))
    several = {macro for macro, found in events.items() if len(found) > 1}
    for file, found in listing.undefs.items():
        order = listing.line_seq.get(file, {})
        for line, macro in found:
            if macro in several:
                events[macro].append((order.get(line, 0), 0, '', (file, line)))
    result = {}
    for macro in sorted(several):
        previous = None
        for _, kind, digest, site in sorted(events[macro]):
            if kind == 0:
                previous = None
                continue
            if previous is not None and previous[0] != digest:
                result.setdefault(macro, []).append((previous[1], site))
            previous = (digest, site)
    return result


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
                category = index.category(condition[1], file, line)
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


# --- the summary's sections ---------------------------------------------------------------------------------
NOT_NAMES = {'if', 'ifdef', 'ifndef', 'elif', 'else', 'endif', 'defined', 'alone', 'umbrella', 'in', 'no', 'directive',
             'compound', 'nested', 'same', 'both', 'and', 'or', 'not', 'under', 'than', 'header', 'includes', 'other',
             'headers', 'the', 'of', 'at', 'line', 'a', 'an', 'is', 'by'}


def names_of(text: str) -> str:
    """The identifiers in a detail, never its text (the summary quotes no SDK text)."""
    return ','.join(sorted(set(model_module.IDENTIFIER.findall(text)) - NOT_NAMES))


def sections(result: Census, texts: dict, path_of: dict, index: Index) -> list:
    """QA-QF of macros-census-rules.md, as summary sections."""
    by_class: dict[str, list] = collections.defaultdict(list)
    for (kind, file, line, name), row in sorted(result.rows.items()):
        by_class[kind].append((file, line, name, row))
    found = []
    # QA: the multi-site macros by name, with each site's class; every site of a name with a conflict.
    body = []
    names: dict[str, list] = collections.defaultdict(list)
    for kind in by_class:
        if kind.startswith('macro-multi-site-differ') or kind in ('undef', 'undef-redefine'):
            for file, line, name, row in by_class[kind]:
                names[name].append((kind, file, line, row['detail'] if kind.endswith(('-open', '-met')) else ''))
    for name, entries in sorted(names.items()):
        kinds = collections.Counter(kind.replace('macro-multi-site-', '') for kind, _, _, _ in entries)
        body.append('%s: %d sites (%s)' % (name, len(entries), ', '.join('%s %d' % item for item in sorted(kinds.items()))))
        if any(kind.endswith(('-open', '-met')) for kind, _, _, _ in entries):
            body += ['    %s %s:%d%s' % (kind.replace('macro-multi-site-', ''), file, line, ' ' + detail if detail else '')
                     for kind, file, line, detail in sorted(entries)]
    found.append(('QA: macros with different bodies, and #undef, by name (sites, and where two meet, listed)', body))
    # QB: the macros declarations come from.
    body = []
    for kind in ('decl-from-macro', 'one-expansion-several-decls'):
        counts = collections.Counter(name for _, _, name, _ in by_class.get(kind, []))
        body.append('%s: %d macros' % (kind, len(counts)))
        body += ['    %s %d' % item for item in sorted(counts.items(), key=lambda item: (-item[1], item[0]))]
    found.append(('QB: the macros declarations are made by', body))
    # QC: functions with different signatures, by file, with the directive around each site.
    body = []
    for file, line, name, row in by_class.get('multi-site-function-differ', []):
        text = texts.get(path_of.get(file, ''))
        around = text.around(line) if text else []
        directive = '#%s %s' % (around[-1][2], names_of(around[-1][3])) if around else 'no directive'
        body.append('%s %s:%d under %s; %s' % (name, file, line, directive, ','.join(sorted(row['variants']))))
    found.append(('QC: multi-site-function-differ, each site and its innermost directive (names only)', body))
    # QD: every reading difference.
    body = []
    for kind in sorted(kind for kind in by_class if kind.startswith('diff-')):
        for file, line, name, row in by_class[kind]:
            body.append('%s %s %s:%d [%s] %s' % (kind, name or '-', file, line, names_of(row['detail']),
                                               ','.join(sorted(row['variants']))))
    found.append(('QD: every reading difference (names only), with its variants', body))
    # QE: compound conditions on cross, guard or once macros; and Q5's list, any macro they name
    # that no SDK header defines.
    body, missing = [], []
    for kind in sorted(by_class):
        match = CONDITION_CLASS.match(kind)
        if not match or (match.group(1) != 'compound' and not match.group(2)):
            continue
        categories = set(match.group(3).split('+'))
        if not categories & {'cross', 'guard', 'once'}:
            continue
        for file, line, name, row in by_class[kind]:
            body.append('%s %s %s:%d %s' % (kind, name, file, line, ','.join(sorted(row['variants']))))
            path = path_of.get(file, '')
            for macro in name.split(','):
                if macro and index.category(macro, path, line) == 'undefined':
                    missing.append('%s %s:%d' % (macro, file, line))
    found.append(('QE: compound or #elif conditions on cross, guard or once macros (F4c)', body))
    found.append(('Q5: macros an F4c condition names that no SDK header defines', missing))
    # QF: the include graph's notes.
    body = ['%s %s [%s]' % (kind, name, ','.join(sorted(row['variants'])))
            for kind in ('graph-include-unresolved', 'graph-include-set-differs') for _, _, name, row in by_class.get(kind, [])]
    found.append(('QF: include graph notes', body))
    # Q8: every #warning, to check against the variants it is active in.
    found.append(('F7: SDK definitions a listing read against clang\'s (report lines, per macro and variant)',
                  sorted({'%s %s' % (name, variant) for _, _, name, row in by_class.get('macro-multi-site-compiler-meets-sdk', [])
                          for variant in re.findall(r'\(([^()]*)\)', row['detail'])})))
    found.append(('Q8: #warning and #pragma GCC warning sites a variant can reach (report lines)',
                  ['%s:%d %s' % (file, line, ','.join(sorted(row['variants']))) for kind in
                   ('diagnostic-warning-possible', 'pragma-GCC-warning-possible') for file, line, _, row in by_class.get(kind, [])]))
    found.append(('Q8: #error and #pragma GCC error sites a variant can reach (each fails the run)',
                  ['%s:%d %s' % (file, line, ','.join(sorted(row['variants']))) for kind in
                   ('diagnostic-error-possible', 'pragma-GCC-error-possible') for file, line, _, row in by_class.get(kind, [])]))
    return found


# --- the run -----------------------------------------------------------------------------------------------
def wrapped_tests(expressions: Iterable[str], bodies: dict) -> set:
    """The compiler tests the conditions make through function-like wrappers (`#define
    __CG_HAS_COMPILER_ATTRIBUTE(attribute) __has_attribute(attribute)`, called as
    `__CG_HAS_COMPILER_ATTRIBUTE(visibility)`): each wrapper's body with the call's arguments in
    place, read again for more calls. `bodies`: {macro: {(parameters, body)}} of the function-like
    definitions."""
    wrappers = {name: found for name, found in bodies.items()
                if any(COMPILER_TESTS.search(body) or set(re.findall(r'[A-Za-z_][A-Za-z0-9_]*', body)) & bodies.keys()
                       for _, body in found)}
    tests, queue, seen = set(), list(expressions), set()
    while queue and len(seen) < 20000:
        expression = queue.pop()
        if expression in seen:
            continue
        seen.add(expression)
        tests |= {match.group(0) for match in COMPILER_TESTS.finditer(expression)}
        for name, found in wrappers.items():
            for call in re.finditer(r'(?<![A-Za-z0-9_])%s\s*\(' % re.escape(name), expression):
                depth, end = 0, None
                for position in range(call.end() - 1, len(expression)):
                    depth += expression[position] == '('
                    depth -= expression[position] == ')'
                    if depth == 0:
                        end = position
                        break
                if end is None:
                    continue
                arguments, current, level = [], '', 0
                for character in expression[call.end():end]:
                    if character == ',' and level == 0:
                        arguments.append(current.strip())
                        current = ''
                        continue
                    level += character == '('
                    level -= character == ')'
                    current += character
                arguments.append(current.strip())
                for parameters, body in found:
                    names = [item.strip() for item in parameters.strip()[1:-1].split(',') if item.strip()]
                    if '#' in body or len(names) != len(arguments) and not (not names and arguments == ['']):
                        continue
                    table = dict(zip(names, arguments))
                    queue.append(re.sub(r'(?<![A-Za-z0-9_])[A-Za-z_][A-Za-z0-9_]*',
                                        lambda match: table.get(match.group(0), match.group(0)), body))
    return tests


def test_values(run_, variant: tuple, texts: dict, work: pathlib.Path, bodies: Optional[dict] = None) -> dict:
    """{compiler test or __has_include, whitespace removed: its value}: every one the headers'
    conditions make, directly or through a function-like wrapper (wrapped_tests), as the variant
    compiles it (probes.feature_values, 64 at a time; one the compiler refuses leaves the others
    answered)."""
    tests = set()
    expressions = []
    for text in texts.values():
        for block in text.blocks:
            for _, kind, expression in text.branches.get((block[0], block[1]), []):
                if kind in ('if', 'elif'):
                    expressions.append(expression)
                    tests |= {match.group(0) for match in COMPILER_TESTS.finditer(expression)}
                    tests |= {match.group(0) for match in HAS_INCLUDE.finditer(expression)}
    tests |= wrapped_tests(expressions, bodies or {})
    tests = sorted({re.sub(r'\s+', '', test): test for test in tests}.items())
    answers = {}
    for start in range(0, len(tests), 64):
        chunk = [test for _, test in tests[start:start + 64]]
        try:
            answers.update(probes.feature_values(run_.toolchain, variant[0], variant[1], work, chunk))
        except probes.ProbeError:
            for test in chunk:
                try:
                    answers.update(probes.feature_values(run_.toolchain, variant[0], variant[1], work, [test]))
                except probes.ProbeError:
                    pass
    return {key: answers[test] for key, test in tests if answers.get(test) is not None}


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
    # What every variant's reading of a file shows (Index), and each variant's definitions (macro_site_rows).
    includes_all: dict[str, set] = {}
    defines_all: dict[str, set] = {}
    seen: dict[str, set] = {}
    met: dict[str, list] = collections.defaultdict(list)
    unreadable: set = set()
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
                unreadable.add(name)
            else:
                listings[header] = listing
        umbrella = listing_of(run_, arch, language, str(umbrellas[language]), len(headers[language]))
        if umbrella is None:
            unreadable.add(name)
        # What every reading of this variant read, and the redefinitions it read.
        seen[name] = set()
        for header, listing in list(listings.items()) + [('(umbrella)', umbrella)]:
            if listing is None:
                continue
            for file, defined in listing.defines.items():
                seen[name] |= {(file, line) for line, _, _ in defined}
            for macro, pairs in meetings(listing).items():
                for first, second in pairs:
                    met[macro].append((name, header, first, second))
        graph = fragments.build_graph(listings, run_.locate, run_.canonical)
        for note in graph.notes:
            kind = 'graph-include-unresolved' if 'resolves to no file' in note else 'graph-include-set-differs'
            result.add(kind, '', 0, note.split(':')[0], note, [name])
        for file, found in graph.defines.items():
            lines = {line for line, _, _ in found}
            defines_all[file] = defines_all[file] & lines if file in defines_all else lines
        for file, found in graph.includes.items():
            includes_all[file] = includes_all[file] & set(found) if file in includes_all else set(found)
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
    index = Index(texts, predefined_names, includes_all, defines_all)
    # The values the evaluator reads (Index.reachable): our configuration per variant, and every
    # compiler test and __has_include the headers' conditions make, as the variant compiles them.
    values = {}
    for variant in VARIANTS:
        name = variant_name(variant)
        values[name] = {macro: found.get(name) for macro, found in defined_values.items()
                        if macro in predefined_names or CONFIG_PATTERN.match(macro)}
        values[name].update(test_values(run_, variant, texts, work))
    index.set_values(values, [variant_name(variant) for variant in VARIANTS if variant_name(variant) not in unreadable])
    path_of = {fragments.label(path): path for path in texts}
    for kind, file, line, name, detail in text_rows(texts, index, seen, entered_in, met) + cycle_rows(edges):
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
    result.sections = sections(result, texts, path_of, index)
    result.sdk = run_.sdk
    for name, found in values.items():
        result.tests[name] = {key: value for key, value in sorted(found.items()) if '(' in key}
    for path, text in texts.items():
        for block in text.blocks:
            for at, kind, expression in text.branches.get((block[0], block[1]), []):
                if kind == 'else':
                    continue
                names = expression_macros(expression)[0] if kind in ('if', 'elif') else {expression}
                result.undefined |= {name for name in names if index.category(name, path, at) == 'undefined'}
    for variant in VARIANTS:
        for macro, value in probes.feature_values(run_.toolchain, variant[0], variant[1], work,
                                                  [item for item in generate.FEATURE_MACROS if '(' in item]).items():
            result.config.setdefault(macro, {})[variant_name(variant)] = value
    return result


def coverage(document: dict) -> tuple[list, list]:
    """(failures, report lines) of a census for generate.py: a row whose class no rule covers fails
    the run (macos-census-rules.md, step 3), as does an #error a variant can reach (Q8); a #warning
    a variant can reach (Q8) and an SDK definition a reading reads against clang's (F7) are report
    lines."""
    failures, report = [], []
    for row in document['rows']:
        where = '%s:%d' % (row['file'], row['line'])
        if rule_of(row['class']) is None:
            failures.append('census: %s %s %s has no rule (%s)' % (row['class'], row['name'] or '-', where,
                                                                 ','.join(row['variants'])))
        elif row['class'] in ('diagnostic-warning-possible',):
            report.append('#warning at %s: a variant can reach it (%s)' % (where, ','.join(row['variants'])))
        elif row['class'] == 'macro-multi-site-compiler-meets-sdk':
            for variant in sorted(set(re.findall(r'\(([^()]*)\)', row['detail']))):
                report.append('macro %s at %s: read against clang\'s definition (%s)' % (row['name'], where, variant))
    return failures, sorted(set(report))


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
