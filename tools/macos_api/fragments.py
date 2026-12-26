"""One fragment per SDK header: what each header declares, in its order, with its own includes.

A wrapper `<X.h>` declares exactly the names the SDK's `<X.h>` declares: it
includes the fragment of the SDK file `<X.h>` resolves to, and each fragment
holds the declarations its SDK header holds (model.Model.sites, the macro
listings) and includes the fragments of the headers its SDK header includes,
at the lines it includes them. Names reach a unit through the SDK's own
include graph and no other way.

Inputs, per variant (architecture x language), from probes on the Mac
against the pinned SDK:

- one listing per public header: `clang -E -dD -dI` of a unit that includes
  only that header. Only the line markers, the include directives (spelled
  name, line) and the `#define` names with a hash of each body are read
  (parse_listing); the body text is never kept.
- the blocks emit.Emitter built, each with its sites.

Guards (each a failure of the run):

- repeat_failures: a name may be in more than one fragment only where the
  SDK repeats it and only as a declaration the SDK may repeat: a forward
  declaration, an extern function or variable, a typedef that defines no
  tag, a macro under an #ifndef guard; every repeat agrees (the same type,
  the same macro body). Any definition in two fragments fails.
- reach_failures: from each public header, every declaration's dependencies
  are declared before it on the way the fragments include each other (a
  macro's anywhere in that header's closure: macros expand at their use).
- unsited: a block no SDK header declares.
"""

import hashlib
import json
import re
from typing import Callable, Iterable, Optional

import emit
import marker
import model as model_module

LINE_MARKER = re.compile(r'^# (\d+) "((?:[^"\\]|\\.)*)"((?: \d+)*)\s*$')
UNDEF = re.compile(r'^#undef ([A-Za-z_][A-Za-z0-9_]*)\s*$')
DEFINE = re.compile(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?(?:\s(.*))?$')
DIRECTIVE = re.compile(r'^#(include|import|include_next|__include_macros) ([<"])(.*)[>"] /\* clang -E -dI \*/\s*$')
RESOURCE = re.compile(r'/lib/clang/[^/]+/include/(.*)$')
MACRO_KINDS = {'macro-value', 'macro-symbol', 'form'}
# A forward declaration's dependency is met by the definition too.
MET_BY = {'fwd-tag': 'record', 'fwd-enum': 'enum', 'fwd-class': 'class', 'fwd-protocol': 'protocol'}


def body_hash(parameters: Optional[str], body: Optional[str]) -> str:
    """A macro definition's identity, without keeping its text: its parameters and its tokens'
    spelling, whitespace collapsed."""
    text = (parameters or '') + ' ' + ' '.join((body or '').split())
    return hashlib.sha256(text.encode('utf-8')).hexdigest()[:16]


class Listing:
    """One `-E -dD -dI` run: the files it entered in order, each file's include directives
    ([line, spelled name, angled, entered file or None, directive]) and its macro definitions
    ((line, name, body hash))."""

    def __init__(self) -> None:
        self.main = ''
        self.root = ''
        self.entered: list[str] = []
        self.includes: dict[str, list] = {}
        self.defines: dict[str, list] = {}
        # {file: {line}}: the lines of each file that produced tokens (not the tokens).
        self.lines: dict[str, set] = {}
        # Where in the run each file was first entered and each macro first defined (output lines).
        self.enter_seq: dict[str, int] = {}
        self.define_seq: dict[str, int] = {}
        # {file: [(line, macro)]}: the #undef lines; {body hash: (parameters, body)}: each
        # definition's text; {macro: body hash}: the definition in force at the end of the run.
        self.undefs: dict[str, list] = {}
        self.bodies: dict[str, tuple] = {}
        self.final: dict[str, str] = {}
        # {file: {line: output line}}: where each line of a file was first read; {file: output line}:
        # where the run first left it (reached_before).
        self.line_seq: dict[str, dict] = {}
        self.leave_seq: dict[str, int] = {}


def reached_before(listing: Listing, file: str, line: int, target: str) -> bool:
    """Whether a run entered `target` before it read past `line` of `file`: an include there that
    the run does not show was skipped because its target was already included (its guard, or an
    #ifndef of that guard around the include: CoreServices.h's `#ifndef __COREFOUNDATION__`)."""
    if target not in listing.enter_seq or file not in listing.enter_seq:
        return False
    later = [sequence for at, sequence in listing.line_seq.get(file, {}).items() if at > line]
    point = min(later) if later else listing.leave_seq.get(file, 1 << 60)
    return listing.enter_seq[target] < point


def parse_listing(text: str) -> Listing:
    """Reads a listing. A line marker sets the file and the next line's number; every other line
    advances it. An include directive is followed by the marker entering its file, unless the
    file was skipped (an include guard, #import or #pragma once): then its target is unknown
    here and build_graph resolves it."""
    listing = Listing()
    seen = set()
    file, line = '', 0
    pending = None
    for sequence, raw in enumerate(text.split('\n')):
        marker = LINE_MARKER.match(raw)
        if marker:
            number, path = int(marker.group(1)), json.loads('"' + marker.group(2) + '"')
            flags = marker.group(3).split()
            if not listing.main:
                listing.main = path
            if '2' in flags and file and file != path:
                listing.leave_seq.setdefault(file, sequence)
            if not path.startswith('<'):
                listing.line_seq.setdefault(path, {}).setdefault(number, sequence)
            if '1' in flags and not path.startswith('<'):
                if pending is not None and pending[3] is None:
                    pending[3] = path
                if file == listing.main and not listing.root:
                    listing.root = path
                if path not in seen:
                    seen.add(path)
                    listing.entered.append(path)
                    listing.enter_seq[path] = sequence
            pending = None
            file, line = path, number
            continue
        if raw.strip() and file:
            listing.line_seq.setdefault(file, {}).setdefault(line, sequence)
        directive = DIRECTIVE.match(raw)
        if directive:
            entry = [line, directive.group(3), directive.group(2) == '<', None, directive.group(1)]
            entries = listing.includes.setdefault(file, [])
            # A file without a guard is read at each inclusion: its directives once each.
            known = next((item for item in entries if item[0] == line and item[1] == entry[1]), None)
            if known is None:
                entries.append(entry)
                pending = entry
            else:
                pending = known
        elif raw.strip():
            pending = None
            define = DEFINE.match(raw)
            if define:
                item = (line, define.group(1), body_hash(define.group(2), define.group(3)))
                defines = listing.defines.setdefault(file, [])
                if item not in defines:
                    defines.append(item)
                listing.define_seq.setdefault(define.group(1), sequence)
                listing.bodies.setdefault(item[2], (define.group(2) or '', ' '.join((define.group(3) or '').split())))
                listing.final[item[1]] = item[2]
            elif UNDEF.match(raw):
                name = UNDEF.match(raw).group(1)
                undefs = listing.undefs.setdefault(file, [])
                if (line, name) not in undefs:
                    undefs.append((line, name))
                listing.final.pop(name, None)
            elif not raw.startswith('#'):
                listing.lines.setdefault(file, set()).add(line)
        line += 1
    return listing


def include_key(spelled: str, angled: bool, includer: str, directive: str) -> tuple:
    """What a directive resolves by: an angled name by the search path alone, a quoted one or an
    #include_next from its includer's directory too."""
    folder = '' if angled and directive != 'include_next' else includer.rsplit('/', 1)[0]
    return spelled, angled, folder, directive == 'include_next'


class Graph:
    """One variant's include graph: {file: [(line, included file)]}, {file: [(line, macro, body
    hash)]}, {public header: the file it resolves to}, and notes for the report."""

    def __init__(self) -> None:
        self.includes: dict[str, list] = {}
        self.defines: dict[str, list] = {}
        self.roots: dict[str, str] = {}
        self.supplier: dict[str, str] = {}
        self.notes: list[str] = []
        self.listings: dict[str, Listing] = {}
        self.learned: dict[tuple, str] = {}
        self.locate: Optional[Callable] = None
        # Order-dependent content (order_conditions): {(file, kind, key): ('ifdef' | 'ifndef', macro)}
        # with kind 'include' (key (line, file)), 'define' (key (line, macro)) or 'line' (key line);
        # {header file: the guard macro of its that a condition tests}; what no single guard decides.
        self.conditions: dict[tuple, tuple] = {}
        self.guards: dict[str, str] = {}
        self.cases: list[str] = []
        # Macros a condition tests that are no header's guard: the macro's own #ifndef around what
        # its definition comes with (_stdlib.h's `extern int __mb_cur_max;` under `#ifndef MB_CUR_MAX`).
        self.own: set = set()
        # Macros a written condition reads as a value whose definition differs between orders
        # (conditions.Folder): the term is written as the SDK writes it, and every definition of
        # theirs is written at its SDK line in our form (macro_text), as the preprocessor reads it.
        self.value_read: set = set()
        # Macros a condition tests that one of clang's headers defines (NULL in stddef.h): that
        # header is their holder, as our fragment includes it as the SDK's does.
        self.resource_held: set = set()
        # The SDK's directives read from its text (sdk_conditions): {file: [(line, macro)]}, the
        # definitions a condition's macro has in the SDK, written at their lines; {(file, macro)}: a
        # file whose `#ifndef macro` block defines the macro (a shared once-macro: ATSFONTREF_DEFINED).
        self.defined_at: dict[str, list] = {}
        self.once: set = set()
        self.undefs: dict[str, list] = {}
        self.bodies: dict[str, tuple] = {}
        # Written by construction (conditions.construct): {file: M} of the SDK's indirect-only
        # headers; {(file, include line): {__need_ macro}} of the selections before an include of
        # clang's headers; [(file, item, case)] of the observed differences a written condition may
        # decide (cases otherwise).
        self.indirect: dict[str, str] = {}
        self.selections: dict[tuple, frozenset] = {}
        self.pending: list[tuple] = []
        # {(file, line): (spelled, angled, directive)}: how the SDK writes each include (any reading).
        self.spellings: dict[tuple, tuple] = {}
        # {(file, 'include', (line, target)): M}: an include the SDK writes under `#ifndef M`, M its
        # target's include guard, that no reading shows because every one has read the target first
        # (conditions.unread_includes). It is part of the header all the same: written under the
        # same directive, never folded away.
        self.text_guarded: dict[tuple, str] = {}

    def resolve(self, spelled: str, angled: bool, file: str, directive: str, target: Optional[str]) -> Optional[str]:
        target = target or self.learned.get(include_key(spelled, angled, file, directive))
        if target is None and self.locate is not None:
            target = self.locate(spelled, angled, file, directive)
        return target

    def items(self, listing: Listing, file: str) -> set:
        """A file's items in one listing: ('include', (line, file)), ('define', (line, macro)),
        ('line', line) for each line that produced tokens."""
        found = set()
        for line, spelled, angled, target, directive in listing.includes.get(file, []):
            if directive == '__include_macros':
                continue
            target = self.resolve(spelled, angled, file, directive, target)
            if target:
                found.add(('include', (line, target)))
        found |= {('define', (line, name)) for line, name, _ in listing.defines.get(file, [])}
        found |= {('line', line) for line in listing.lines.get(file, ())}
        return found

    def condition(self, file: str, kind: str, key) -> Optional[tuple]:
        return self.conditions.get((file, kind, key))


def canonical_listing(listing: Listing, canonical: Callable) -> Listing:
    """The listing with each path the file it is (an SDK symlink, usr/include/pthread.h to
    pthread/pthread.h, names one file, which the preprocessor reads once)."""
    result = Listing()
    result.main = canonical(listing.main) if listing.main else ''
    result.root = canonical(listing.root) if listing.root else ''
    for file in listing.entered:
        if canonical(file) not in result.entered:
            result.entered.append(canonical(file))
            result.enter_seq[canonical(file)] = listing.enter_seq.get(file, 0)
    result.define_seq = dict(listing.define_seq)
    result.bodies = dict(listing.bodies)
    for file, lines in listing.line_seq.items():
        merged = result.line_seq.setdefault(canonical(file), {})
        for at, sequence in lines.items():
            merged[at] = min(merged.get(at, sequence), sequence)
    for file, sequence in listing.leave_seq.items():
        result.leave_seq[canonical(file)] = min(result.leave_seq.get(canonical(file), sequence), sequence)
    result.final = dict(listing.final)
    for file, undefs in listing.undefs.items():
        merged = result.undefs.setdefault(canonical(file), [])
        merged.extend(item for item in undefs if item not in merged)
    for file, lines in listing.lines.items():
        result.lines.setdefault(canonical(file), set()).update(lines)
    for file, entries in listing.includes.items():
        merged = result.includes.setdefault(canonical(file), [])
        for line, spelled, angled, target, directive in entries:
            entry = [line, spelled, angled, canonical(target) if target else None, directive]
            if entry not in merged:
                merged.append(entry)
    for file, defines in listing.defines.items():
        merged = result.defines.setdefault(canonical(file), [])
        merged.extend(item for item in defines if item not in merged)
    return result


def build_graph(listings: dict, locate: Optional[Callable] = None, canonical: Optional[Callable] = None) -> Graph:
    """The graph of one variant from its listings ({public header: Listing}). A file's includes and
    macros are those of its supplier: the listing that reads the most of it (its lines, includes
    and definitions together), the first in header order among equals. A file whose own #ifndef
    skips its body in one reading is read whole in another (sys/_types/_size_t.h's `#ifndef
    _SIZE_T`, after clang's stddef.h has defined it), and the whole is what our fragment writes
    under that #ifndef. Another listing that includes other headers in it is noted. A skipped
    directive resolves to the file the same spelling entered from the same place in any listing,
    else to `locate(spelled, angled, includer, directive)`. Paths go through `canonical` (the
    file a path is) first."""
    if canonical is not None:
        listings = {header: canonical_listing(listing, canonical) for header, listing in listings.items()}
        if locate is not None:
            raw_locate = locate
            locate = lambda *arguments: (lambda found: canonical(found) if found else None)(raw_locate(*arguments))  # noqa: E731
    learned: dict[tuple, str] = {}
    for header in sorted(listings):
        for file, entries in listings[header].includes.items():
            for line, spelled, angled, target, directive in entries:
                if target:
                    learned.setdefault(include_key(spelled, angled, file, directive), target)
    graph = Graph()
    graph.listings = listings
    graph.learned = learned
    graph.locate = locate
    reach: dict[str, tuple] = {}
    for header in sorted(listings):
        listing = listings[header]
        for file in listing.entered:
            count = len(listing.lines.get(file, ())) + len(listing.includes.get(file, [])) + \
                len(listing.defines.get(file, []))
            if file not in reach or count > reach[file][0]:
                reach[file] = (count, header)
    others: list[tuple] = []
    for header in sorted(listings):
        listing = listings[header]
        if listing.root:
            graph.roots[header] = listing.root
        for file in listing.entered:
            edges = []
            for line, spelled, angled, target, directive in listing.includes.get(file, []):
                if directive == '__include_macros':
                    continue
                target = target or learned.get(include_key(spelled, angled, file, directive))
                if target is None and locate is not None:
                    target = locate(spelled, angled, file, directive)
                if target is None:
                    graph.notes.append('include %s in %s: resolves to no file' % (spelled, label(file)))
                    continue
                if (line, target) not in edges:
                    edges.append((line, target))
                graph.spellings.setdefault((file, line), (spelled, angled, directive))
            defines = list(listing.defines.get(file, []))
            graph.bodies.update(listing.bodies)
            if resource_name(file) and file in graph.includes:
                # clang's header: what any reading of it shows (our fragments include it whole, with
                # none of the SDK's `__need_` selections, and its once-macros pair with what they guard).
                graph.includes[file] = sorted(set(graph.includes[file]) | set(edges))
                graph.defines[file] = sorted(set(graph.defines[file]) | set(defines))
                graph.undefs[file] = sorted(set(graph.undefs[file]) | set(listing.undefs.get(file, [])))
                continue
            if (reach[file][1] == header or resource_name(file)) and file not in graph.includes:
                graph.includes[file] = edges
                graph.defines[file] = defines
                graph.undefs[file] = list(listing.undefs.get(file, []))
                graph.supplier[file] = header
            else:
                others.append((file, header, edges))
    for file, header, edges in others:
        if file in graph.supplier and \
                [target for _, target in graph.includes[file]] != [target for _, target in edges]:
            graph.notes.append('header %s: includes other headers under %s than under %s'
                               % (label(file), header, graph.supplier[file]))
    return graph


def label(path: str) -> str:
    return model_module.header_name(path) or resource_name(path) or path.rsplit('/', 1)[-1]


def resource_name(path: str) -> str:
    """The name clang's own header is included by ('' for any other file)."""
    match = RESOURCE.search(path)
    return match.group(1) if match else ''


def fragment_path(path: str) -> str:
    """The fragment of an SDK file, as included: stxmac/sdk/include/sys/types.h."""
    name = model_module.header_name(path)
    return 'stxmac/sdk/' + name if name else ''


def macro_sites(graph: Graph) -> dict:
    """{macro: [(file, line, body hash)]}: every header that defines it, in file and line order."""
    result: dict[str, list] = {}
    for file in sorted(graph.defines):
        # clang's own headers (__float_infinity_nan.h) are the compiler's: never a site of ours.
        if not model_module.header_name(file):
            continue
        for line, name, digest in graph.defines[file]:
            result.setdefault(name, []).append((file, line, digest))
    return result


# --- order-dependent content -----------------------------------------------------------------------
def describe(item: tuple) -> str:
    kind, key = item
    if kind == 'include':
        return 'the include of %s at line %d' % (label(key[1]), key[0])
    if kind == 'define':
        return 'the definition of %s at line %d' % (key[1], key[0])
    return 'line %d' % key


def guard_candidates(listing: Listing) -> dict:
    """{file: the first macro it defines}: its include guard, if it has one (verified for each
    guard a condition is found to test)."""
    found = {}
    for file, defines in listing.defines.items():
        if defines:
            found[file] = min(defines)[1]
    return found


def standalone_lines(graph: Graph, umbrella: Listing) -> dict:
    """{public header: {file: {line}}}: lines a file produces when its public header is read alone
    and not in the umbrella (zconf.h's `typedef unsigned char Byte;`, under `#if
    !defined(__MACTYPES__)`). The declarations there are in no dump of the umbrella; the caller
    dumps those headers alone."""
    found: dict[str, dict] = {}
    for file, header in sorted(graph.supplier.items()):
        if file not in umbrella.enter_seq or not model_module.header_name(file):
            continue
        lines = graph.listings[header].lines.get(file, set()) - umbrella.lines.get(file, set())
        if lines:
            found.setdefault(header, {})[file] = lines
    return found


CONDITIONAL = re.compile(r'^\s*#\s*(ifdef|ifndef|if|elifdef|elifndef|elif|else|endif)\b(.*)$')
DEFINED = re.compile(r'^\s*(!\s*)?defined\s*(?:\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)|\s+([A-Za-z_][A-Za-z0-9_]*))\s*$')


def directive_lines(lines: list, code: Optional[list] = None) -> list:
    """[(line, text)] of a header's directives, comments and continued lines read as the
    preprocessor reads them; `code` collects the lines that hold anything else."""
    found = []
    in_comment = False
    index = 0
    while index < len(lines):
        number = index + 1
        text = lines[index]
        while text.endswith('\\') and index + 1 < len(lines):
            index += 1
            text = text[:-1] + lines[index]
        index += 1
        if in_comment:
            if '*/' not in text:
                continue
            text = text.split('*/', 1)[1]
            in_comment = False
        text = re.sub(r'/\*.*?\*/', ' ', text)
        if '/*' in text:
            text, in_comment = text.split('/*', 1)[0], True
        text = text.split('//', 1)[0]
        if re.match(r'^\s*#', text):
            found.append((number, text.strip()))
        elif text.strip() and code is not None:
            code.append(number)
    return found


def include_guard(lines: list) -> Optional[tuple]:
    """(start line, end line, macro) of a header's own include guard: its first directive is
    `#ifndef G` (or `#if !defined(G)`), its second `#define G`, and the block's #endif is its last
    directive. The fragment's own guard stands for it: never a condition on content."""
    code: list = []
    found = directive_lines(lines, code)
    if len(found) < 3:
        return None
    opening = re.match(r'^#\s*(?:ifndef\s+([A-Za-z_][A-Za-z0-9_]*)|if\s+!\s*defined\s*\(?\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)?)\s*$',
                       found[0][1])
    if not opening:
        return None
    macro = opening.group(1) or opening.group(2)
    if not re.match(r'^#\s*define\s+%s(\s|$)' % re.escape(macro), found[1][1]):
        return None
    blocks = conditional_blocks(lines)
    guard = next((block for block in blocks if block[0] == found[0][0]), None)
    if guard is None or guard[1] != found[-1][0] or guard[4] is not None or guard[5]:
        return None
    if any(at < guard[0] or at > guard[1] for at in code):
        return None  # content outside it: a block of the header's, not its guard
    return guard[0], guard[1], macro


def conditional_blocks(lines: list) -> list:
    """The conditional blocks of a header's text: [start line, end line, kind, expression, the
    line of its #else or None, whether it has an #elif]."""
    blocks, stack = [], []
    for number, text in directive_lines(lines):
        match = CONDITIONAL.match(text)
        if not match:
            continue
        kind, expression = match.group(1), match.group(2).strip()
        if kind in ('if', 'ifdef', 'ifndef'):
            stack.append([number, None, kind, expression, None, False])
        elif not stack:
            continue
        elif kind in ('elif', 'elifdef', 'elifndef'):
            stack[-1][5] = True
        elif kind == 'else':
            stack[-1][4] = number
        else:
            entry = stack.pop()
            entry[1] = number
            blocks.append(entry)
    return blocks


def single_condition(block: list, line: int) -> Optional[tuple]:
    """('ifdef' | 'ifndef', macro) that holds at `line` inside one conditional block, when the
    block tests one macro's definition alone; None for anything compound."""
    start, end, kind, expression, other, elif_ = block
    if elif_:
        return None
    if kind in ('ifdef', 'ifndef'):
        if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', expression):
            return None
        condition = (kind, expression)
    else:
        match = DEFINED.match(expression)
        if not match:
            return None
        condition = ('ifndef' if match.group(1) else 'ifdef', match.group(2) or match.group(3))
    if other is not None and line > other:
        condition = ('ifndef' if condition[0] == 'ifdef' else 'ifdef', condition[1])
    return condition


def fixed_block(block: list, file: str, readings: list) -> bool:
    """Whether a conditional block reads the same in every reading because what it tests is fixed:
    each macro its expression names is defined by this header before the block, alike in every
    reading (sys/_types/_size_t.h's `#if USE_CLANG_STDDEF`, which it defines from
    `__has_feature(modules)` at lines 28-32), and the compiler's own tests (`__has_feature(x)`) are
    our configuration's (ruling 1)."""
    expression = re.sub(r'\b(__has_feature|__has_extension|__has_include|__has_include_next|__has_attribute|'
                        r'__has_builtin|__building_module)\s*\([^)]*\)', ' ', block[3])
    names = set(model_module.IDENTIFIER.findall(expression)) - {'defined'}
    for name in names:
        seen = [sorted(item for item in reading.defines.get(file, []) if item[1] == name and item[0] < block[0])
                for reading in readings]
        if not seen[0] or any(each != seen[0] for each in seen[1:]):
            return False
    return True


def sdk_directive(blocks: list, line: int, common: set, guard: Optional[tuple] = None,
                  fixed: Callable = lambda block: False) -> tuple:
    """(condition, block) of the SDK's own directive that decides an item at `line`, read from
    its text: the innermost block around it, when every block outside it is read the same in
    both orders (it holds a line both orders read, outside the inner one) and the inner one is
    not (no line both read in the item's branch). (None, reason) otherwise."""
    # The header's own include guard (include_guard) is the fragment's guard: never the condition.
    around = sorted((block for block in blocks if block[0] < line < block[1]
                     and not (guard and (block[0], block[1]) == guard[:2])), key=lambda block: block[0])
    if not around:
        return None, 'and no directive of the SDK\'s stands around it'
    inner = around[-1]
    low, high = (inner[4], inner[1]) if inner[4] is not None and line > inner[4] else (inner[0], inner[4] or inner[1])
    if any(low < at < high for at in common):
        return None, 'and the directive around it reads the same in both orders (another condition decides it)'
    for outer in around[:-1]:
        if not fixed(outer) and not any(outer[0] < at < outer[1] and not inner[0] <= at <= inner[1] for at in common):
            return None, 'and nested conditions decide it together'
    condition = single_condition(inner, line)
    if condition is None:
        return None, 'and its directive is compound (`#%s %s`)' % (inner[2], inner[3])
    return condition, inner


def sdk_conditions(graph: Graph, umbrella: Listing, alone: Listing, file: str, header: str, items: dict,
                   source: Callable, written: set) -> None:
    """Writes, for each item one order holds and the other does not ({item: present in the
    umbrella only}), the SDK's own directive around it, read from the header's text: a single
    `#ifdef M`, `#ifndef M` or `#if [!]defined(M)`, where an SDK header defines M. That header's
    fragment defines M at its SDK line (under the SDK's own `#ifndef M` too, where the SDK has one:
    a shared once-macro). Anything compound is a case."""
    blocks = conditional_blocks(source(file))
    guard = include_guard(source(file))
    common = {key if kind == 'line' else key[0] for kind, key in graph.items(umbrella, file) & graph.items(alone, file)
              if kind in ('line', 'include')}
    for item, wanted in sorted(items.items()):
        where = 'present %s' % ('only after other headers' if wanted else 'only when read alone')
        line = item[1] if item[0] == 'line' else item[1][0]
        condition, found = sdk_directive(blocks, line, common, guard,
                                         lambda block: fixed_block(block, file, [umbrella, alone]))
        if condition is None:
            case = '%s in %s (read through <%s>): %s, %s' % (describe(item), label(file), header, where, found)
            if 'no directive' in found:
                graph.cases.append(case)
                continue
            # Compound or nested: the directives written by construction (conditions.construct)
            # decide it, or it is a case. The item joins the graph either way.
            graph.pending.append((file, item, case))
            if wanted and item[0] == 'include' and item[1] not in graph.includes[file]:
                graph.includes[file] = sorted(graph.includes[file] + [item[1]])
            if wanted and item[0] == 'define':
                for entry in umbrella.defines.get(file, []):
                    if entry[:2] == item[1] and entry not in graph.defines.get(file, []):
                        graph.defines[file] = sorted(graph.defines.get(file, []) + [entry])
            continue
        macro = condition[1]
        holders = sorted({(other, at, digest) for listing in [umbrella] + list(graph.listings.values())
                          for other, defines in listing.defines.items() for at, name, digest in defines
                          if name == macro and model_module.header_name(other)})
        if not holders and macro not in written:
            graph.cases.append('%s in %s (read through <%s>): %s, under `#%s %s`, which no SDK header defines'
                               % (describe(item), label(file), header, where, condition[0], macro))
            continue
        graph.conditions[(file,) + item] = condition
        if wanted and item[0] == 'include' and item[1] not in graph.includes[file]:
            graph.includes[file] = sorted(graph.includes[file] + [item[1]])
        if macro in written:
            graph.own.add(macro)  # a macro we write: its definitions are blocks of ours
            continue
        for other, at, digest in holders:
            entries = graph.defined_at.setdefault(other, [])
            if (at, macro) in entries:
                continue
            entries.append((at, macro))
            entries.sort()
            if (at, macro, digest) not in graph.defines.setdefault(other, []):
                graph.defines[other] = sorted(graph.defines[other] + [(at, macro, digest)])
            # The holder's own block around its definition, when it is `#ifndef M`: the once-macro.
            other_blocks = conditional_blocks(source(other)) if other != file else blocks
            other_guard = include_guard(source(other))
            # The holder's own include guard defines its macro for the whole header: no once-block.
            around = sorted((block for block in other_blocks if block[0] < at < block[1]
                             and not (other_guard and (block[0], block[1]) == other_guard[:2])), key=lambda block: block[0])
            if around and single_condition(around[-1], at) == ('ifndef', macro):
                start, end = around[-1][0], around[-1][1]
                graph.once.add((other, macro))
                graph.conditions[(other, 'define', (at, macro))] = ('ifndef', macro)
                for inside in range(start + 1, end):
                    graph.conditions.setdefault((other, 'line', inside), ('ifndef', macro))
                for include in graph.includes.get(other, []):
                    if start < include[0] < end:
                        graph.conditions.setdefault((other, 'include', include), ('ifndef', macro))


def order_conditions(graph: Graph, umbrella: Listing, probe: Callable, verify: Callable, relevant: Callable,
                     source: Optional[Callable] = None, written: Iterable[str] = ()) -> None:
    """Finds, for each item a header holds in one order of inclusion and not in another, the
    guard macro of an earlier header whose definition decides it, as the SDK writes it: `#ifdef
    _STDIO_H_` around rpc/xdr.h's xdrstdio_create, `#if !defined(__MACTYPES__)` around zconf.h's
    Byte, `#ifdef _CTYPE_H_` around xlocale.h's include of xlocale/_ctype.h.

    - The orders are the umbrella's (every public header) and the file's public header alone.
      An item in the umbrella only is decided by an earlier header's guard being defined
      (`ifdef`); one in the header alone only, by it not being defined (`ifndef`).
    - `probe(header, macros)` reads the header alone after our definitions of `macros`: the
      candidates are the guards of the headers the umbrella reads before the file and the header
      alone does not. All of them decide the item, then halves of them do, down to one. An item
      no candidate decides, or only a combination or either of two, is a case for the owner
      (graph.cases), never approximated.
    - `verify(file, macro)` checks the macro is that header's guard (the header reads as empty
      after it); `relevant(file, item, in_umbrella)` keeps the items that matter (each include,
      the definitions of macros we write, the lines that hold a declaration).
    Items decided are recorded in graph.conditions, and those the umbrella alone reaches join
    the graph; a file the umbrella alone reaches joins it whole (its content is unconditional
    once its include is reached). With `source(file)` (the SDK header's text), the directives are
    read from the text instead (sdk_conditions), never searched for; `written` names the macros
    we write ourselves."""
    written = set(written)
    for file, entries in umbrella.includes.items():
        for line, spelled, angled, target, directive in entries:
            if target:
                graph.learned.setdefault(include_key(spelled, angled, file, directive), target)
    candidates_of = guard_candidates(umbrella)
    holders: dict[str, str] = {}
    verified: dict[tuple, bool] = {}
    for file in umbrella.entered:
        if file not in graph.includes and (model_module.header_name(file) or resource_name(file)):
            graph.includes[file] = sorted(key for kind, key in graph.items(umbrella, file) if kind == 'include')
            graph.defines[file] = list(umbrella.defines.get(file, []))
            graph.undefs[file] = list(umbrella.undefs.get(file, []))
    graph.bodies.update(umbrella.bodies)
    for file in list(umbrella.entered):
        header = graph.supplier.get(file)
        if header is None or not model_module.header_name(file):
            continue
        alone = graph.listings[header]
        in_umbrella = graph.items(umbrella, file)
        in_alone = graph.items(alone, file)
        positive = {item for item in in_umbrella - in_alone if relevant(file, item, True)}
        negative = {item for item in in_alone - in_umbrella if relevant(file, item, False)}
        # An include one reading does not show because its target was already included there is
        # the same include: written always (our fragments have guards). Any other is decided below.
        for item in sorted(positive):
            if item[0] == 'include' and reached_before(alone, file, item[1][0], item[1][1]):
                positive.discard(item)
                if item[1] not in graph.includes[file]:
                    graph.includes[file] = sorted(graph.includes[file] + [item[1]])
        negative = {item for item in negative
                    if not (item[0] == 'include' and reached_before(umbrella, file, item[1][0], item[1][1]))}
        if not positive and not negative:
            continue
        if source is not None:
            sdk_conditions(graph, umbrella, alone, file, header,
                           {**{item: True for item in positive}, **{item: False for item in negative}}, source, written)
            continue
        before = umbrella.enter_seq.get(file, 0)
        candidates = sorted({candidates_of[other] for other in umbrella.entered
                             if umbrella.enter_seq.get(other, 0) < before and other not in alone.enter_seq
                             and other in candidates_of and other != file})
        # The macros this file defines in one order and not the other: a macro's own #ifndef may
        # hold more than its definition.
        for macro in candidates:
            holders.setdefault(macro, next(other for other in umbrella.entered if candidates_of.get(other) == macro))
        own = sorted({key[1] for kind, key in (in_umbrella ^ in_alone) if kind == 'define'} - set(candidates))
        candidates = sorted(set(candidates) | set(own))
        for items, wanted in ((positive, True), (negative, False)):
            if not items:
                continue
            def holds(item: tuple, listing: Listing) -> bool:
                if file not in listing.enter_seq:
                    return False
                return (item in graph.items(listing, file)) == wanted
            decided, undecided = decide(items, candidates, lambda macros: probe(header, macros), holds)
            for item, reason in sorted(undecided.items()):
                graph.cases.append('%s in %s (read through <%s>): present %s, %s'
                                   % (describe(item), label(file), header,
                                      'only after other headers' if wanted else 'only when read alone', reason))
            for item, macro in sorted(decided.items()):
                if macro in own:
                    if item[0] == 'define' and item[1][1] == macro:
                        continue  # the macro's own #ifndef: a repeat, which the macro guards judge
                    graph.conditions[(file,) + item] = ('ifdef' if wanted else 'ifndef', macro)
                    graph.own.add(macro)
                    continue
                holder = holders[macro]
                if (holder, macro) not in verified:
                    verified[(holder, macro)] = verify(holder, macro)
                if not verified[(holder, macro)]:
                    graph.cases.append('%s in %s (read through <%s>): decided by %s, which is not %s\'s guard'
                                       % (describe(item), label(file), header, macro, label(holder)))
                    continue
                graph.conditions[(file,) + item] = ('ifdef' if wanted else 'ifndef', macro)
                graph.guards[holder] = macro
                if wanted and item[0] == 'include' and item[1] not in graph.includes[file]:
                    graph.includes[file] = sorted(graph.includes[file] + [item[1]])
                if wanted and item[0] == 'define':
                    line, name = item[1]
                    for entry in umbrella.defines.get(file, []):
                        if entry[:2] == (line, name) and entry not in graph.defines[file]:
                            graph.defines[file] = sorted(graph.defines[file] + [entry])


def decide(items: set, candidates: list, test: Callable, holds: Callable) -> tuple:
    """({item: the one candidate macro that decides it}, {item: why none does}) by halving: an
    item that all the candidates decide is decided by one half, by the other, by both (either of
    two: undecided) or by neither (a combination: undecided)."""
    decided: dict = {}
    undecided: dict = {}
    if not candidates:
        return decided, {item: 'and no earlier header\'s guard can decide it' for item in items}
    listing = test(candidates)
    reached = {item for item in items if holds(item, listing)}
    for item in items - reached:
        undecided[item] = 'and no header guard decides it (a feature macro or another condition)'

    def split(group: set, macros: list) -> None:
        if len(macros) == 1:
            for item in group:
                decided[item] = macros[0]
            return
        half = len(macros) // 2
        first, second = macros[:half], macros[half:]
        first_listing, second_listing = test(first), test(second)
        by_first = {item for item in group if holds(item, first_listing)}
        by_second = {item for item in group if holds(item, second_listing)}
        for item in by_first & by_second:
            undecided[item] = 'and either of two headers\' guards decides it'
        for item in group - by_first - by_second:
            undecided[item] = 'and only a combination of headers\' guards decides it'
        if by_first - by_second:
            split(by_first - by_second, first)
        if by_second - by_first:
            split(by_second - by_first, second)

    if reached:
        split(reached, candidates)
    return decided, undecided


def defines_before(graph: Graph, file: str, macro: str, line: int) -> bool:
    """Whether a file's fragment defines a macro before a line: its guard (defined first), or a
    definition written at its SDK line."""
    return graph.guards.get(file) == macro or any(name == macro and at < line for at, name in graph.defined_at.get(file, []))


def exclusive(first: tuple, second: tuple, graph: Graph) -> bool:
    """Whether two sites (file, line, condition) can never both be read:
    - one stands under `#ifndef M` where the other's fragment defines M before the other site (its
      header guard, or a definition at its SDK line);
    - they stand under `#ifdef M` and `#ifndef M`;
    - a shared once-macro: both stand under `#ifndef M` and each one's block defines M
      (ATSFONTREF_DEFINED in CTFont.h and ATSTypes.h), so whichever is read first is the one.
    A macro's own `#ifndef` around its definition does not count (repeat_failures judges it)."""
    (file_a, line_a, cond_a), (file_b, line_b, cond_b) = first, second
    if cond_b and cond_b[0] == 'ifndef' and defines_before(graph, file_a, cond_b[1], line_a + 1):
        return True
    if cond_a and cond_a[0] == 'ifndef' and defines_before(graph, file_b, cond_a[1], line_b + 1):
        return True
    if cond_a and cond_a == cond_b and cond_a[0] == 'ifndef' and \
            (file_a, cond_a[1]) in graph.once and (file_b, cond_a[1]) in graph.once:
        return True
    return bool(cond_a and cond_b and cond_a[1] == cond_b[1] and {cond_a[0], cond_b[0]} == {'ifdef', 'ifndef'})


def undef_site(graph: Graph, name: str, file: str, line: int) -> bool:
    """Whether a definition of `name` at `line` of `file` follows the SDK's `#undef name` in that
    file, with no definition of it between (_mb_cur_max.h: `#undef MB_CUR_MAX` then its own)."""
    undone = [at for at, macro in graph.undefs.get(file, []) if macro == name and at < line]
    if not undone:
        return False
    return not any(macro == name and max(undone) < at < line for at, macro, _ in graph.defines.get(file, []))


def condition_names(condition: tuple) -> set:
    """The macros a condition tests: ('ifdef' | 'ifndef', M) or ('if', expression)."""
    if condition[0] != 'if':
        return {condition[1]}
    import census
    text = census.HAS_INCLUDE.sub(' ', condition[1])
    text = census.COMPILER_TESTS.sub(' ', text)
    return set(model_module.IDENTIFIER.findall(text)) - {'defined'}


def holds(condition: Optional[tuple], defined: dict) -> bool:
    """Whether a condition holds where `defined` ({macro: its body, '' when we wrote it}) is what a
    reading has defined: `defined(M)` by presence, a name by its integer body (0 when undefined)."""
    if condition is None:
        return True
    if condition[0] != 'if':
        return (condition[1] in defined) == (condition[0] == 'ifdef')
    import census
    text = re.sub(r'\bdefined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)',
                  lambda match: ' %d ' % int(match.group(1) in defined), condition[1])

    def value(match) -> str:
        body = defined.get(match.group(0))
        if body is None:
            return '0'
        number = re.fullmatch(r'\(?\s*(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\s*\)?', body.strip())
        if not number:
            raise census.Unknown(match.group(0))
        return str(int(number.group(1), 16) if number.group(1)[1:2] in ('x', 'X') else int(number.group(1)))

    text = re.sub(r'(?<![0-9A-Za-z_])[A-Za-z_][A-Za-z0-9_]*', value, text)
    tokens, position = [], 0
    while text[position:].strip():
        match = census.TOKEN.match(text, position)
        if not match or match.group(2):
            raise census.Unknown(text[position:position + 8])
        position = match.end()
        if match.group(1):
            digits = match.group(1)
            tokens.append(int(digits, 16) if digits[1:2] in ('x', 'X') else
                          int(digits, 8) if digits.startswith('0') and len(digits) > 1 else int(digits))
        else:
            tokens.append(match.group(3))
    return bool(census.evaluate(tokens))


def site_condition(graph: Graph, block: emit.Block, file: str, line: int) -> Optional[tuple]:
    if block.kind in MACRO_KINDS:
        return graph.condition(file, 'define', (line, block.name))
    return graph.condition(file, 'line', line)


def guard_failures(files: dict, graphs: dict) -> list:
    """Each guard macro a condition tests must be defined by its header's fragment, which must be
    written: the condition then holds whatever the order a unit includes them in."""
    failures = set()
    # Only the conditions the text writes need holders (one on an item the text leaves out, such as
    # a definition of a macro not ours, needs none).
    written = set()
    for path, text in files.items():
        for line in text.split('\n'):
            if re.match(r'^#\s*(if|ifdef|ifndef|elif)\b', line):
                written |= set(model_module.IDENTIFIER.findall(line))
    for variant, graph in graphs.items():
        tested = set()
        for condition in graph.conditions.values():
            tested |= condition_names(condition)
        tested |= set(graph.indirect.values())
        tested &= written
        # One of clang's headers holds what it defines (NULL in __stddef_null.h), whichever path
        # wrote the condition.
        held = {name for file, entries in graph.defines.items() if resource_name(file) for _, name, _ in entries}
        tested -= graph.own | graph.resource_held | held
        # A name no file of the variant defines (an attribute's name in `__CG_HAS_COMPILER_ATTRIBUTE(
        # deprecated)`) reads alike in every order: it needs no holder.
        defined_anywhere = {name for entries in graph.defines.values() for _, name, _ in entries}
        tested &= defined_anywhere | set(graph.guards.values()) | set(graph.indirect.values())
        for macro in sorted(tested):
            holders = [file for file, guard in graph.guards.items() if guard == macro]
            holders += [file for file, entries in graph.defined_at.items() if any(name == macro for _, name in entries)]
            if not holders:
                failures.add('condition on %s: no fragment of ours defines it at its SDK site (%s %s)'
                             % (macro, variant[0], variant[1]))
                continue
            for holder in holders:
                text = files.get('include/' + fragment_path(holder), '')
                # Object-like or function-like (makedev, a holder of its own name's test).
                if not re.search(r'^#define %s(\s|\(|$)' % re.escape(macro), text, re.MULTILINE):
                    failures.add('condition on %s: the fragment of %s does not define it' % (macro, label(holder)))
    return sorted(failures)


# --- placing the blocks -------------------------------------------------------------------------------
def first_sites(block: emit.Block) -> dict:
    """{file: (line, order)} of the block's first site in each file. A site is (file, line,
    signature[, order]); the order is the declaration's in the dump."""
    found: dict[str, tuple] = {}
    for site in block.sites:
        position = (site[1], site[3] if len(site) > 3 else 0)
        if site[0] not in found or position < found[site[0]]:
            found[site[0]] = position
    return found


def line_order(keys: list, blocks: dict) -> list:
    """Blocks of one declaration (a record and the tags its member list defines) in dependency
    order; a forward declaration's dependency is met by the definition."""
    if len(keys) < 2:
        return list(keys)
    subset = {}
    for key in keys:
        deps = set()
        for dep in blocks[key].deps:
            if dep not in keys and dep[0] in MET_BY and (MET_BY[dep[0]], dep[1]) in keys:
                dep = (MET_BY[dep[0]], dep[1])
            deps.add(dep)
        subset[key] = emit.Block(key[0], key[1], '', deps)
    return emit.topological(subset)


def place(graph: Graph, blocks: dict) -> dict:
    """{file: [item]} of one variant, each file's items in its order: (line, 'include', file,
    condition) at the include's line, (line, 'block', key, condition) at the block's first line in
    that file; the condition is the order-dependent one the SDK writes there, or None. One line's
    blocks (a macro's expansion) go in the dump's order, after that line's include; the blocks of
    one node (a record and its nested tags) by their dependencies."""
    per_file: dict[str, dict] = {}
    for key, block in blocks.items():
        for file, position in first_sites(block).items():
            if file in graph.includes:
                per_file.setdefault(file, {}).setdefault(position, []).append(key)
    result = {}
    for file in set(graph.includes) | set(per_file) | set(graph.defined_at):
        lines: dict[tuple, list] = {}
        for line, target in graph.includes.get(file, []):
            lines.setdefault((line, -1), []).append(
                (line, 'include', target, graph.condition(file, 'include', (line, target))))
        for line, macro in graph.defined_at.get(file, []):
            lines.setdefault((line, -0.5), []).append(
                (line, 'define', macro, graph.condition(file, 'define', (line, macro))))
        for (line, order), keys in per_file.get(file, {}).items():
            lines.setdefault((line, order), []).extend(
                (line, 'block', key, site_condition(graph, blocks[key], file, line))
                for key in line_order(sorted(keys), blocks))
        result[file] = [item for position in sorted(lines) for item in lines[position]]
    return result


def unsited(graph: Graph, blocks: dict) -> list:
    """Blocks that no reached SDK header declares (forward declarations with no site are never
    built)."""
    return sorted('%s %s' % key for key, block in blocks.items()
                  if not any(file in graph.includes for file in first_sites(block)))


# --- guards ---------------------------------------------------------------------------------------------
def repeat_failures(blocks: dict, guarded: dict, graph: Optional[Graph] = None, notes: Optional[list] = None) -> list:
    """Names in more than one fragment where the SDK may not repeat them, or whose repeats
    differ. `guarded` is {(macro, file): whether that file's definition stands under an #ifndef
    of the macro}. Repeats that differ, or a macro defined without its own #ifndef, hold only
    where every two of its sites are exclusive (exclusive: the SDK's order conditions keep them
    from both being read)."""
    failures = []
    graph = graph if graph is not None else Graph()
    for key, block in sorted(blocks.items()):
        files = sorted(first_sites(block))
        if len(files) < 2:
            continue
        where = ', '.join(label(file) for file in files)
        signatures = {site[2] for site in block.sites}
        conditioned_sites = [(file, first_sites(block)[file][0], site_condition(graph, block, file, first_sites(block)[file][0]))
                             for file in files]
        apart = all(exclusive(first, second, graph) for index, first in enumerate(conditioned_sites)
                    for second in conditioned_sites[index + 1:])
        if block.kind in MACRO_KINDS:
            if apart:
                continue
            # F7, by the census's own rule code (census.f7_verdicts): the same body at every site,
            # exclusive sites, a site under its own #ifndef or after the SDK's #undef, or the one
            # unprotected site among protected ones. Only two unprotected sites with different
            # bodies that one reading reads both fail.
            import census
            undone = {file for file in files if undef_site(graph, block.name, file, first_sites(block)[file][0])}
            by_file = {}
            for site in block.sites:
                if site[0] in files and (site[1], site[3] if len(site) > 3 else 0) == first_sites(block)[site[0]]:
                    by_file.setdefault(site[0], site[2])
            live = [(file, line, by_file.get(file, ''), condition) for file, line, condition in conditioned_sites]
            verdicts, conflicts = census.f7_verdicts(
                live, lambda first, second: not exclusive((first[0], first[1], first[3]),
                                                          (second[0], second[1], second[3]), graph),
                lambda entry: 'own-ifndef' if guarded.get((block.name, entry[0])) else
                'after-undef' if entry[0] in undone else '')
            open_ = [label(entry[0]) for entry in live if verdicts[entry] == 'differ-open']
            # Covered (F7, ruled 2026-12-25): every site is written as the SDK has it, with its own
            # #ifndef and #undef, so a redefinition in some order is the SDK's own. Reported, to be seen.
            single = [label(entry[0]) for entry in live if verdicts[entry] == 'differ-single-open']
            if single and notes is not None:
                notes.append('macro %s: differ-single-open, unprotected in %s among %s; every site as the SDK '
                             'writes it' % (block.name, ', '.join(single), where))
            if open_:
                failures.append('macro %s: defined differently in %s, without an #ifndef guard or an #undef before '
                                'it in %s' % (block.name, where, ', '.join(open_)))
        elif (block.definition or block.kind not in emit.REPEATABLE) and not apart:
            failures.append('%s %s: a definition in %s' % (block.kind, block.name, where))
        elif len(signatures) > 1 and not apart:
            failures.append('%s %s: declared differently in %s' % (block.kind, block.name, where))
    return failures


def reach_failures(graph: Graph, items: dict, blocks: dict, headers: Iterable[str],
                   resource: Optional[dict] = None) -> list:
    """For each public header: the declarations whose dependencies its fragments do not declare
    first, walking the includes as the preprocessor does (each fragment once). One of clang's
    headers is walked as any other: what it declares (`resource`, {file: {block key}}) is
    declared there, though we never write it; our fragment includes the same header."""
    resource = resource or {}
    def known(dep: tuple) -> bool:
        return dep in blocks or (dep[0] in MET_BY and (MET_BY[dep[0]], dep[1]) in blocks)

    def met(dep: tuple, declared: set) -> bool:
        return dep in declared or (dep[0] in MET_BY and (MET_BY[dep[0]], dep[1]) in declared)

    failures = set()
    emitted = {value for entries in items.values() for _, kind, value, _ in entries if kind not in ('include', 'define')}
    for header in sorted(headers):
        root = graph.roots.get(header)
        if root is None:
            continue
        declared: set = set()
        entered: set = set()
        # {macro: its body ('' for ours and for guards)}: what the walk has defined.
        defined: dict = {}
        deferred = []

        def body_of(file: str, line: int, name: str) -> str:
            digest = next((digest for at, macro, digest in graph.defines.get(file, []) if (at, macro) == (line, name)), None)
            return graph.bodies.get(digest, ('', ''))[1]

        def active(condition: Optional[tuple]) -> bool:
            import census
            try:
                return holds(condition, defined)
            except census.Unknown:
                # A term read as a value, written as the SDK writes it (graph.value_read): the
                # compiler evaluates it; the walk takes the branch.
                if condition_names(condition) & graph.value_read:
                    return True
                failures.add('#if %s: a value <%s> cannot evaluate' % (condition[1], header))
                return True

        def visit(file: str) -> None:
            if resource_name(file):
                # The __need_ selection the includer made: what clang's header declares under it.
                # A selection reads the header again, as the compiler does (no guard stops it).
                needs = frozenset(name for name in defined if name.startswith('__need_'))
                selected = resource.get((file, needs)) if needs else None
                for name in needs:
                    defined.pop(name, None)
                if selected is not None:
                    # What the selection declares and leaves defined, across the clang headers it reads.
                    declared.update(selected)
                    for name in resource.get((file, needs, 'defines'), ()):
                        defined[name] = ''
                    return
            if file in entered:
                return
            entered.add(file)
            if file in graph.indirect and graph.indirect[file] not in defined:
                failures.add('%s: <%s> reaches it without %s, which its includer must define first'
                             % (label(file), header, graph.indirect[file]))
            if resource_name(file):
                declared.update(resource.get(file, ()))
                # clang's header: its once-macros with what they guard (`_SIZE_T` with size_t), as
                # the compiler reads it; whichever of it and the SDK's block comes first is the one.
                undone = {name for _, name in graph.undefs.get(file, [])}
                for line, name, _ in graph.defines.get(file, []):
                    if name not in undone and not name.startswith('__need_'):
                        defined[name] = body_of(file, line, name)
            else:
                declared.update(resource.get(file, ()))
            if file in graph.guards:
                defined[graph.guards[file]] = ''
            # One SDK block is tested once, at its directive: the items of a run under one condition
            # share its value (its own #define inside it does not turn off what follows it).
            previous, taken = None, True
            for line, kind, value, condition in items.get(file, []):
                if condition is None or condition != previous:
                    taken = active(condition)
                previous = condition
                if not taken:
                    continue
                if kind == 'include':
                    visit(value)
                    continue
                if kind == 'define':
                    defined[value] = body_of(file, line, value)
                    continue
                block = blocks[value]
                if block.kind in MACRO_KINDS:
                    if (file, line) in block.site_guarded and block.name in defined:
                        continue  # under its own #ifndef, after another definition
                    defined[block.name] = ''
                    deferred.append((value, file, line))
                else:
                    for dep in sorted(block.site_deps.get((file, line), block.deps)):
                        if known(dep) and not met(dep, declared):
                            failures.add('%s %s in %s needs %s %s, which <%s> does not declare before it'
                                         % (block.kind, block.name, label(file), dep[0], dep[1], header))
                declared.add(value)

        visit(root)
        # A macro binds where it is used: what its form names must be declared somewhere in the
        # variant's emitted set, not by its own header or before it (mem_alloc's calloc).
        for value, file, line in deferred:
            for dep in sorted(blocks[value].site_deps.get((file, line), blocks[value].deps)):
                if known(dep) and not met(dep, emitted) and not any(met(dep, set(found)) for found in resource.values()):
                    failures.add('%s %s needs %s %s, which the variant does not emit'
                                 % (blocks[value].kind, blocks[value].name, dep[0], dep[1]))
    return sorted(failures)


# --- the text --------------------------------------------------------------------------------------------
def emitted_fragments(graphs: dict, placed: dict) -> set:
    """The SDK files whose fragments are written: those that declare something, include one of
    clang's headers, or include such a fragment, in any variant."""
    keep = set()
    for variant, items in placed.items():
        for file, entries in items.items():
            if not fragment_path(file):
                continue
            if any(item[1] == 'block' for item in entries) or \
                    any(item[1] == 'include' and resource_name(item[2]) for item in entries):
                keep.add(file)
    # A header whose guard (or another macro) a condition tests is written, so that it defines it.
    for graph in graphs.values():
        keep |= {file for file in list(graph.guards) + list(graph.defined_at) if fragment_path(file)}
    changed = True
    while changed:
        changed = False
        for variant, items in placed.items():
            for file, entries in items.items():
                if file in keep or not fragment_path(file):
                    continue
                if any(item[1] == 'include' and item[2] in keep for item in entries):
                    keep.add(file)
                    changed = True
    return keep


def public_name(graph: Graph, file: str, line: int, target: str) -> str:
    """The public header an SDK include names, when we write a wrapper of it: the SDK's angled
    `#include <math.h>` (or #import) whose target is the file that header resolves to. Our fragment
    includes that name as the SDK writes it, so the include path resolves it as it resolves the
    SDK's: libc++'s wrapper first in C++ (math.h, which then #include_next's ours), our wrapper
    otherwise. '' for an include of an internal header (sys/_types/_size_t.h) and #include_next."""
    spelled = graph.spellings.get((file, line))
    if not spelled or not spelled[1] or spelled[2] not in ('include', 'import'):
        return ''
    return spelled[0] if graph.roots.get(spelled[0]) == target else ''


def include_lines(target: str, graph: Graph, keep: set, seen: Optional[set] = None, file: str = '',
                  line: int = 0) -> list:
    """The directives an include of `target` becomes: its fragment; for one of clang's headers, the
    header itself and the fragments of the SDK headers it reaches with #include_next (which our
    tree, holding no SDK, does not reach)."""
    if fragment_path(target):
        if target not in keep:
            return []
        name = public_name(graph, file, line, target) if file else ''
        return ['#include <%s>' % (name or fragment_path(target))]
    name = resource_name(target)
    if not name:
        return []
    seen = seen if seen is not None else set()
    if target in seen:
        return []
    seen.add(target)
    lines = ['#include <%s>' % name] if len(seen) == 1 else []
    for _, child in graph.includes.get(target, []):
        for line in include_lines(child, graph, keep, seen):
            if line not in lines:
                lines.append(line)
    return lines


def conditioned(texts: dict) -> str:
    """One item's text across the variants that have it: {text: {variant}}."""
    groups = sorted(texts.items(), key=lambda item: min(emit.VARIANTS.index(variant) for variant in item[1]))
    if len(groups) == 1 and emit.condition_for(groups[0][1]) is None:
        return groups[0][0]
    chunk = []
    for index, (text, variants) in enumerate(groups):
        chunk.append('%s %s\n%s' % ('#if' if index == 0 else '#elif', emit.condition_for(variants), text))
    chunk.append('#endif')
    return '\n'.join(chunk)


def merged_order(items: Iterable[tuple], rank: dict, sequences: list) -> list:
    """One order of the union of the variants' items that keeps each variant's order (an item one
    variant lacks, such as Objective-C's protocol before a typedef both have, stays where its
    variant has it); ready items go by line, then by their place in the variants."""
    import heapq
    wanted = set(items)
    after: dict[tuple, set] = {item: set() for item in wanted}
    before_count = {item: 0 for item in wanted}
    for sequence in sequences:
        kept = [item for item in sequence if item in wanted]
        for first, second in zip(kept, kept[1:]):
            if second not in after[first]:
                after[first].add(second)
                before_count[second] += 1
    def key(item: tuple) -> tuple:
        # Total and deterministic: line, place in the variants, then the item's own fields as text.
        # An item's condition is None in a variant that writes it bare and a tuple in one that writes
        # it under a directive (condition_splits): never compared as they are.
        return (item[0], rank[item], item[1], str(item[2]), '' if item[3] is None else ' '.join(item[3]))

    ready = [(key(item), item) for item in wanted if before_count[item] == 0]
    heapq.heapify(ready)
    order, done = [], set()
    while len(order) < len(wanted):
        if not ready:
            # The variants disagree on an order; the earliest item not yet written goes next.
            ready = [min((key(item), item) for item in wanted if item not in done)]
        _, item = heapq.heappop(ready)
        if item in done:
            continue
        done.add(item)
        order.append(item)
        for user in sorted(after[item], key=key):
            before_count[user] -= 1
            if before_count[user] == 0:
                heapq.heappush(ready, (key(user), user))
    return order


def condition_splits(placed: dict) -> list:
    """The items one SDK file holds at one line under different conditions in different variants
    (bare in one, under `#ifdef M` in another): the folding read them differently, as the
    variants' readings differ (C reads fewer headers than C++). Each is written once per condition,
    under the variants' test; a report line names it."""
    found: dict[tuple, dict] = {}
    for variant, items in placed.items():
        for file, entries in items.items():
            for line, kind, value, condition in entries:
                found.setdefault((file, line, kind, str(value)), {}).setdefault(condition, set()).add(variant)
    lines = []
    for (file, line, kind, value), conditions in sorted(found.items()):
        if len(conditions) > 1:
            parts = ['%s in %s' % ('bare' if condition is None else '#%s %s' % condition,
                                   ', '.join('%s %s' % variant for variant in sorted(variants)))
                     for condition, variants in sorted(conditions.items(), key=lambda entry: str(entry[0]))]
            lines.append('%s %s at line %d of %s: %s' % (kind, value, line, label(file), '; '.join(parts)))
    return lines


def macro_text(graph: Graph, file: str, line: int, macro: str) -> str:
    """A holder's definition of a macro a condition tests, at its SDK line, in our form: its integer
    value where the SDK's body is one (`#define ATSFONTREF_DEFINED 1`), the bare definition where
    the SDK's body is empty, else the definition's meaning, its preprocessing tokens normalized (no
    comments, no formatting), as expansion.py writes it. Never an empty body for a body that is
    not (sys/_types/_null.h's NULL, tested by `#ifndef NULL`, was written `#define NULL`):
    empty_body_failures."""
    digest = next((digest for at, name, digest in graph.defines.get(file, []) if (at, name) == (line, macro)), None)
    parameters, body = graph.bodies.get(digest, ('', ''))
    import expansion
    names = expansion.parameters_of(parameters) if parameters.strip() else []
    head = '%s(%s)' % (macro, ', '.join('...' if name == '__VA_ARGS__' else name for name in names)) \
        if parameters.strip() else macro
    number = re.fullmatch(r'\(?\s*(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\s*\)?', body.strip())
    if number and not parameters and macro not in graph.value_read:
        digits = number.group(1)
        value = int(digits, 16) if digits[1:2] in ('x', 'X') else int(digits, 8) if digits.startswith('0') and \
            len(digits) > 1 else int(digits)
        return '#define %s %d' % (macro, value)
    return ('#define %s %s' % (head, ' '.join(expansion.tokens(body)))).rstrip()


EMPTY_DEFINE = re.compile(r'#define ([A-Za-z_][A-Za-z0-9_]*)')


def empty_body_failures(graphs: dict, placed: dict, variant_blocks: dict) -> list:
    """Every object-like macro a fragment writes with an empty body at an SDK line whose own body
    is not empty, in any variant: a definition that drops the SDK's value (`#define NULL` for
    `#define NULL __DARWIN_NULL`) compiles wherever no expression uses it, so it is a fault here.
    A macro whose SDK body is empty (an include guard, `#define __BEGIN_DECLS` in C) is not."""
    found = set()
    for variant, files in placed.items():
        graph = graphs[variant]
        for file, items in files.items():
            sdk = {(line, name): graph.bodies.get(digest, ('', ''))[1].strip()
                   for line, name, digest in graph.defines.get(file, [])}
            for item in items:
                if item[1] == 'define':
                    text = macro_text(graph, file, item[0], item[2])
                elif item[1] == 'include':
                    continue
                else:
                    block = variant_blocks.get(variant, {}).get(item[2])
                    if block is None:
                        continue
                    text = block.site_texts.get((file, item[0]), block.text)
                written = EMPTY_DEFINE.fullmatch(text.strip())
                if written and sdk.get((item[0], written.group(1))):
                    found.add('macro %s at line %d of %s: the SDK\'s body is not empty and ours is (%s %s)'
                              % (written.group(1), item[0], label(file), variant[0], variant[1]))
    return sorted(found)


def guard_name(path: str) -> str:
    return 'STXMAC_' + re.sub(r'[^A-Za-z0-9]', '_', path[len('stxmac/'):]).upper()


def fragment_text(file: str, graphs: dict, placed: dict, variant_blocks: dict, keep: set) -> str:
    """The fragment of one SDK file: its items in its order, each under the condition of the
    variants that have it; includes stand outside `extern "C"`."""
    rank: dict[tuple, int] = {}
    texts: dict[tuple, dict] = {}
    for variant in emit.VARIANTS:
        items = placed.get(variant, {}).get(file)
        if items is None:
            continue
        for index, item in enumerate(items):
            if item[1] == 'include':
                text = '\n'.join(include_lines(item[2], graphs[variant], keep, file=file, line=item[0]))
                if not text:
                    continue
            elif item[1] == 'define':
                text = macro_text(graphs[variant], file, item[0], item[2])
            else:
                block = variant_blocks[variant][item[2]]
                text = block.site_texts.get((file, item[0]), block.text)
            texts.setdefault(item, {}).setdefault(text, set()).add(variant)
            rank[item] = min(rank.get(item, index), index)
    order = merged_order(texts, rank, [placed.get(variant, {}).get(file) or [] for variant in emit.VARIANTS])
    path = fragment_path(file)
    body = []
    open_c = False
    open_condition = None
    # Items under one SDK directive in a row stand in one block, as the SDK writes them.
    for item in order:
        chunk = conditioned(texts[item])
        wants_c = item[1] != 'include'
        # A run under one condition is one block, tested once (its own #define inside does not
        # turn off what follows); extern "C" opens and closes inside it.
        if open_condition is not None and item[3] != open_condition:
            if open_c:
                body += ['#ifdef __cplusplus', '}', '#endif']
                open_c = False
            body.append('#endif')
            open_condition = None
        if item[3] is not None and open_condition is None:
            if open_c:
                body += ['#ifdef __cplusplus', '}', '#endif']
                open_c = False
            body.append('%s %s' % ({'ifdef': '#ifdef', 'ifndef': '#ifndef', 'if': '#if'}[item[3][0]], item[3][1]))
            open_condition = item[3]
        if wants_c != open_c:
            body += ['#ifdef __cplusplus', 'extern "C" {' if wants_c else '}', '#endif']
            open_c = wants_c
        body.append(chunk)
    if open_c:
        body += ['#ifdef __cplusplus', '}', '#endif']
    if open_condition is not None:
        body.append('#endif')
    text = '\n'.join(body)
    head = ['/* <%s>: STXlib\'s declarations of what this SDK header declares, in its order, with its includes.'
            % path[len('stxmac/sdk/'):],
            '   Generated by tools/macos_api/generate.py from facts observed on a Mac (GENERATION.json);',
            '   regenerate, do not edit. */',
            '#ifndef %s' % guard_name(path), '#define %s' % guard_name(path)]
    # The SDK's own guard of this header, where a condition of the SDK's tests it.
    for macro in sorted({graph.guards[file] for graph in graphs.values() if file in graph.guards}):
        head.append('#define %s' % macro)
    # The SDK's indirect-only header: the same directive, with our own message (F4).
    for macro in sorted({graph.indirect[file] for graph in graphs.values() if file in graph.indirect}):
        through = sorted({label(holder) for graph in graphs.values() for holder, entries in graph.defined_at.items()
                          if any(name == macro for _, name in entries)} |
                         {label(holder) for graph in graphs.values() for holder, guard in graph.guards.items()
                          if guard == macro})
        head += ['#ifndef %s' % macro,
                 '#error "<%s> is read only through %s, which defines %s first"'
                 % (path[len('stxmac/sdk/'):], ' or '.join('<%s>' % name for name in through) or 'its includer', macro),
                 '#endif']
        # The marker the tree's compiles read (marker.py): the fragment that includes this one,
        # which a unit reads it through; one that is not itself indirect-only first, so the chain
        # ends there (dispatch/base.h is read through dispatch/dispatch.h, not dispatch/block.h).
        holders = {includer for graph in graphs.values() for includer, edges in graph.includes.items()
                   if fragment_path(includer) and includer in keep and any(target == file for _, target in edges)}
        includers = sorted(holders, key=lambda includer: (any(includer in graph.indirect for graph in graphs.values()),
                                                          fragment_path(includer)))
        if includers:
            head.append(marker.marker_line('indirect-only', fragment_path(includers[0]), path))
    head += ['', '#include <stxmac/supplement.h>']
    if re.search(r'\bbool\b', text):
        head += ['#if !defined(__cplusplus)', '#include <stdbool.h>', '#endif']
    if '__m128' in text:
        head += ['#if defined(__x86_64__)', '#include <emmintrin.h>', '#endif']
    return '\n'.join(head + ['', text, '', '#endif']) + '\n'


def wrapper_text(header: str, graphs: dict, keep: set) -> str:
    """A public header: the fragment of the SDK file it resolves to, per variant."""
    texts: dict[str, set] = {}
    for variant in emit.VARIANTS:
        graph = graphs.get(variant)
        root = graph.roots.get(header) if graph else None
        if root is None:
            continue
        text = '\n'.join(include_lines(root, graph, keep))
        texts.setdefault(text, set()).add(variant)
    lines = ['/* <%s>: STXlib\'s macOS declarations, as the SDK\'s <%s> declares them. Generated by '
             'tools/macos_api/generate.py; do not edit. */' % (header, header), '#pragma once']
    if len(texts) == 1:
        text = next(iter(texts))
        if text:
            lines.append(text)
    elif texts:
        lines.append(conditioned({text: variants for text, variants in texts.items()}))
    return '\n'.join(lines) + '\n'


def render(graphs: dict, variant_blocks: dict) -> tuple[dict, dict, set]:
    """({include path: fragment text}, {variant: placed items}, kept files)."""
    placed = {variant: place(graphs[variant], blocks) for variant, blocks in variant_blocks.items()}
    keep = emitted_fragments(graphs, placed)
    files = {}
    for file in sorted(keep):
        files['include/' + fragment_path(file)] = fragment_text(file, graphs, placed, variant_blocks, keep)
    return files, placed, keep


def flatten(files: dict, path: str, seen: Optional[set] = None) -> str:
    """The text a unit reads from `path` of a generated tree, our includes expanded once each (no
    condition evaluated): what the text guards read."""
    seen = seen if seen is not None else set()
    if path in seen or path not in files:
        return ''
    seen.add(path)
    out = []
    for line in files[path].split('\n'):
        match = re.match(r'^#include <((?:stxmac/)?[^>]+)>$', line)
        if match and ('include/' + match.group(1)) in files:
            out.append(flatten(files, 'include/' + match.group(1), seen))
        else:
            out.append(line)
    return '\n'.join(out)
