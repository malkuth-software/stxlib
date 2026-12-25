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
import model as model_module

LINE_MARKER = re.compile(r'^# (\d+) "((?:[^"\\]|\\.)*)"((?: \d+)*)\s*$')
DEFINE = re.compile(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?(?:\s(.*))?$')
DIRECTIVE = re.compile(r'^#(include|import|include_next|__include_macros) ([<"])(.*)[>"] /\* clang -E -dI \*/\s*$')
RESOURCE = re.compile(r'/lib/clang/[^/]+/include/(.*)$')
MACRO_KINDS = {'macro-value', 'macro-symbol', 'form'}
# A forward declaration's dependency is met by the definition too.
MET_BY = {'fwd-tag': 'record', 'fwd-class': 'class', 'fwd-protocol': 'protocol'}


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


def parse_listing(text: str) -> Listing:
    """Reads a listing. A line marker sets the file and the next line's number; every other line
    advances it. An include directive is followed by the marker entering its file, unless the
    file was skipped (an include guard, #import or #pragma once): then its target is unknown
    here and build_graph resolves it."""
    listing = Listing()
    seen = set()
    file, line = '', 0
    pending = None
    for raw in text.split('\n'):
        marker = LINE_MARKER.match(raw)
        if marker:
            number, path = int(marker.group(1)), json.loads('"' + marker.group(2) + '"')
            flags = marker.group(3).split()
            if not listing.main:
                listing.main = path
            if '1' in flags and not path.startswith('<'):
                if pending is not None and pending[3] is None:
                    pending[3] = path
                if file == listing.main and not listing.root:
                    listing.root = path
                if path not in seen:
                    seen.add(path)
                    listing.entered.append(path)
            pending = None
            file, line = path, number
            continue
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


def canonical_listing(listing: Listing, canonical: Callable) -> Listing:
    """The listing with each path the file it is (an SDK symlink, usr/include/pthread.h to
    pthread/pthread.h, names one file, which the preprocessor reads once)."""
    result = Listing()
    result.main = canonical(listing.main) if listing.main else ''
    result.root = canonical(listing.root) if listing.root else ''
    for file in listing.entered:
        if canonical(file) not in result.entered:
            result.entered.append(canonical(file))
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
    macros are those of the first listing (in header order) that entered it; a later listing that
    reads it otherwise (a header whose includes depend on what came before) is noted. A skipped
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
            defines = list(listing.defines.get(file, []))
            if file not in graph.includes:
                graph.includes[file] = edges
                graph.defines[file] = defines
                graph.supplier[file] = header
            elif [target for _, target in graph.includes[file]] != [target for _, target in edges]:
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
    """{file: [item]} of one variant, each file's items in its order: (line, 'include', file) at
    the include's line, (line, 'block', key) at the block's first line in that file. One line's
    blocks (a macro's expansion) go in the dump's order, after that line's include; the blocks of
    one node (a record and its nested tags) by their dependencies."""
    per_file: dict[str, dict] = {}
    for key, block in blocks.items():
        for file, position in first_sites(block).items():
            if file in graph.includes:
                per_file.setdefault(file, {}).setdefault(position, []).append(key)
    result = {}
    for file in set(graph.includes) | set(per_file):
        lines: dict[tuple, list] = {}
        for line, target in graph.includes.get(file, []):
            lines.setdefault((line, -1), []).append((line, 'include', target))
        for (line, order), keys in per_file.get(file, {}).items():
            lines.setdefault((line, order), []).extend((line, 'block', key) for key in line_order(sorted(keys), blocks))
        result[file] = [item for position in sorted(lines) for item in lines[position]]
    return result


def unsited(graph: Graph, blocks: dict) -> list:
    """Blocks that no reached SDK header declares (forward declarations with no site are never
    built)."""
    return sorted('%s %s' % key for key, block in blocks.items()
                  if not any(file in graph.includes for file in first_sites(block)))


# --- guards ---------------------------------------------------------------------------------------------
def repeat_failures(blocks: dict, guarded: dict) -> list:
    """Names in more than one fragment where the SDK may not repeat them, or whose repeats
    differ. `guarded` is {(macro, file): whether that file's definition stands under an #ifndef
    of the macro}."""
    failures = []
    for key, block in sorted(blocks.items()):
        files = sorted(first_sites(block))
        if len(files) < 2:
            continue
        where = ', '.join(label(file) for file in files)
        signatures = {site[2] for site in block.sites}
        if block.kind in MACRO_KINDS:
            if len(signatures) > 1:
                failures.append('macro %s: defined differently in %s' % (block.name, where))
            unguarded = [label(file) for file in files if not guarded.get((block.name, file))]
            if unguarded:
                failures.append('macro %s: defined in %s, without an #ifndef guard in %s'
                                % (block.name, where, ', '.join(unguarded)))
        elif block.definition or block.kind not in emit.REPEATABLE:
            failures.append('%s %s: a definition in %s' % (block.kind, block.name, where))
        elif len(signatures) > 1:
            failures.append('%s %s: declared differently in %s' % (block.kind, block.name, where))
    return failures


def reach_failures(graph: Graph, items: dict, blocks: dict, headers: Iterable[str]) -> list:
    """For each public header: the declarations whose dependencies its fragments do not declare
    first, walking the includes as the preprocessor does (each fragment once)."""
    def known(dep: tuple) -> bool:
        return dep in blocks or (dep[0] in MET_BY and (MET_BY[dep[0]], dep[1]) in blocks)

    def met(dep: tuple, declared: set) -> bool:
        return dep in declared or (dep[0] in MET_BY and (MET_BY[dep[0]], dep[1]) in declared)

    failures = set()
    for header in sorted(headers):
        root = graph.roots.get(header)
        if root is None:
            continue
        declared: set = set()
        entered: set = set()
        deferred = []

        def visit(file: str) -> None:
            if file in entered:
                return
            entered.add(file)
            for _, kind, value in items.get(file, []):
                if kind == 'include':
                    visit(value)
                    continue
                block = blocks[value]
                if block.kind in MACRO_KINDS:
                    deferred.append(value)
                else:
                    for dep in sorted(block.deps):
                        if known(dep) and not met(dep, declared):
                            failures.add('%s %s in %s needs %s %s, which <%s> does not declare before it'
                                         % (block.kind, block.name, label(file), dep[0], dep[1], header))
                declared.add(value)

        visit(root)
        for value in deferred:
            for dep in sorted(blocks[value].deps):
                if known(dep) and not met(dep, declared):
                    failures.add('%s %s needs %s %s, which <%s> does not declare'
                                 % (blocks[value].kind, blocks[value].name, dep[0], dep[1], header))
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
            if any(kind == 'block' for _, kind, _ in entries) or \
                    any(kind == 'include' and resource_name(value) for _, kind, value in entries):
                keep.add(file)
    changed = True
    while changed:
        changed = False
        for variant, items in placed.items():
            for file, entries in items.items():
                if file in keep or not fragment_path(file):
                    continue
                if any(kind == 'include' and value in keep for _, kind, value in entries):
                    keep.add(file)
                    changed = True
    return keep


def include_lines(target: str, graph: Graph, keep: set, seen: Optional[set] = None) -> list:
    """The directives an include of `target` becomes: its fragment; for one of clang's headers, the
    header itself and the fragments of the SDK headers it reaches with #include_next (which our
    tree, holding no SDK, does not reach)."""
    if fragment_path(target):
        return ['#include <%s>' % fragment_path(target)] if target in keep else []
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
    ready = [(item[0], rank[item], item) for item in wanted if before_count[item] == 0]
    heapq.heapify(ready)
    order, done = [], set()
    while len(order) < len(wanted):
        if not ready:
            # The variants disagree on an order; the earliest item not yet written goes next.
            ready = [min((item[0], rank[item], item) for item in wanted if item not in done)]
        _, _, item = heapq.heappop(ready)
        if item in done:
            continue
        done.add(item)
        order.append(item)
        for user in sorted(after[item]):
            before_count[user] -= 1
            if before_count[user] == 0:
                heapq.heappush(ready, (user[0], rank[user], user))
    return order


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
                text = '\n'.join(include_lines(item[2], graphs[variant], keep))
                if not text:
                    continue
            else:
                text = variant_blocks[variant][item[2]].text
            texts.setdefault(item, {}).setdefault(text, set()).add(variant)
            rank[item] = min(rank.get(item, index), index)
    order = merged_order(texts, rank, [placed.get(variant, {}).get(file) or [] for variant in emit.VARIANTS])
    path = fragment_path(file)
    body = []
    open_c = False
    for item in order:
        chunk = conditioned(texts[item])
        include = item[1] == 'include'
        if include and open_c:
            body += ['#ifdef __cplusplus', '}', '#endif']
            open_c = False
        if not include and not open_c:
            body += ['#ifdef __cplusplus', 'extern "C" {', '#endif']
            open_c = True
        body.append(chunk)
    if open_c:
        body += ['#ifdef __cplusplus', '}', '#endif']
    text = '\n'.join(body)
    head = ['/* <%s>: STXlib\'s declarations of what this SDK header declares, in its order, with its includes.'
            % path[len('stxmac/sdk/'):],
            '   Generated by tools/macos_api/generate.py from facts observed on a Mac (GENERATION.json);',
            '   regenerate, do not edit. */',
            '#ifndef %s' % guard_name(path), '#define %s' % guard_name(path), '', '#include <stxmac/supplement.h>']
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
