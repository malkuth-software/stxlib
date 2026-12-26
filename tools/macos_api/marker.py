"""The read-through marker of a generated fragment, and the unit a fragment is compiled as.

A fragment that is not compiled by itself carries one marker line, naming the fragment that
includes it and the name that fragment includes it by:

    // stxmac indirect-only: read through <X>, which includes it as <Y>
    // stxmac not alone: read through <X>, which includes it as <Y>

indirect-only: the SDK's header #errors unless its umbrella defined a macro first (dispatch/queue.h
through dispatch/dispatch.h). not alone: the SDK's header does not compile by itself, because it
uses what an earlier header declares (IOKit/hid/IOHIDBase.h uses CFIndex and leaves
CoreFoundation to its includer).

The unit (unit_text) is the includer's text with the fragment's in place of its include line,
following the includer's own marker in turn up to a fragment that has none: the generator's
compile of the tree (generate.py, compile_tree) and the tree census (proofs/b1/tools/census.py)
both compile that unit, so the two agree. Standard library only: the census imports it on hosts
with no SDK.
"""

import re

MARKER = re.compile(r'^// stxmac (indirect-only|not alone): read through <([^>]+)>, which includes it as <([^>]+)>$',
                    re.MULTILINE)
# A chain longer than this is a cycle of markers.
LONGEST_CHAIN = 32


def marker_line(kind: str, through: str, spelled: str) -> str:
    return '// stxmac %s: read through <%s>, which includes it as <%s>' % (kind, through, spelled)


def include_at(lines: list, spelled: str):
    """The index of the line that includes <spelled>, or None."""
    pattern = re.compile(r'\s*#\s*(include|import)\s*<' + re.escape(spelled) + r'>\s*')
    return next((index for index, line in enumerate(lines) if pattern.fullmatch(line)), None)


def unit_text(read, relative: str, body: str, label=lambda path: path):
    """(unit text, fault): the unit `relative` (whose text is `body`) is compiled as. `read(path)` is
    a path's text, or None where there is none; paths are `relative`'s spelling, with the includer's
    include name in place of the fragment's. Every line keeps its own file's label (`label(path)`)
    and number. A fault (a marker whose includer or include is not found, or a cycle) is reported
    with the file read alone."""
    alone = '#line 1 "%s"\n' % label(relative) + body
    unit, current, own, seen = alone, relative, body, {relative}
    while True:
        found = MARKER.search(own)
        if found is None:
            return unit, None
        _, through, spelled = found.groups()
        if not current.endswith('/' + spelled):
            return alone, 'read-through marker: %s is not <%s>' % (current, spelled)
        includer = current[:-len(spelled)] + through
        if includer in seen or len(seen) > LONGEST_CHAIN:
            return alone, 'read-through marker: %s is read through itself' % includer
        text = read(includer)
        if text is None:
            return alone, 'read-through marker: %s is not in the tree' % includer
        lines = text.split('\n')
        at = include_at(lines, spelled)
        if at is None:
            return alone, 'read-through marker: %s does not include <%s>' % (includer, spelled)
        unit = '\n'.join(['#line 1 "%s"' % label(includer)] + lines[:at] + [unit.rstrip('\n'),
                         '#line %d "%s"' % (at + 2, label(includer))] + lines[at + 1:])
        seen.add(includer)
        current, own = includer, text


def includers(files: dict, path: str, prefix: str = 'include/') -> list:
    """The fragments of `files` ({tree path: text}) that include `path` (an include name under
    `prefix`) by that name, those with no marker first: a chain through them is shortest."""
    found = [name[len(prefix):] for name, text in files.items()
             if name.startswith(prefix) and include_at(text.split('\n'), path) is not None]
    return sorted(found, key=lambda name: (MARKER.search(files[prefix + name]) is not None, name))


def with_marker(text: str, line: str) -> str:
    """The fragment's text with the marker line where fragments.py writes the indirect-only one:
    after the guard and the SDK's directives, before the supplement's include."""
    lines = text.split('\n')
    at = next((index for index, item in enumerate(lines) if item == '#include <stxmac/supplement.h>'), None)
    if at is None:
        return text
    # The blank line before the supplement's include stays before it.
    at = at - 1 if at > 0 and lines[at - 1] == '' else at
    return '\n'.join(lines[:at] + [line] + lines[at:])
