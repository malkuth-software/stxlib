"""Reads clang's JSON AST dump of a translation unit one top-level node at a time.

The generator runs `clang -fsyntax-only -Xclang -ast-dump=json` on the Mac
over a translation unit that includes the SDK headers our sources include.
The dump of AppKit and Foundation is a few gigabytes, too large to load as
one JSON value. clang writes it pretty-printed with an indent of two, so the
translation unit's own children begin with a line of exactly four spaces and
`{` and end with a line of four spaces and `}` (JSON strings hold no raw
newline, so such a line is always structure). `top_level_spans` finds those
spans with plain string searches; a node is decoded only when the caller
asks for it.

Source locations: clang writes a location's `file` only when it differs
from the previous location it wrote, in text order (JSONNodeDumper's
LastLocFilename). `FileTracker` replays that: the last `file` written in a
span is the current file for the next span, and a node's own file is the
one its `loc` names, else the current one. `includedFrom` blocks name the
includer and are skipped. A location's `line` is elided the same way (written
only when it differs from the last one written), so the tracker replays the
line with the file: fragments.py orders each header's declarations by it.

Nothing here keeps any text of the dump: the reader returns decoded nodes,
from which the model takes names, kinds, type spellings and attributes.
"""

import json
import re
from typing import Iterator, Optional

NODE_START = '\n    {\n'
NODE_END = '\n    }'
# A location's file, or an includedFrom block (alternative 1, skipped).
FILE_PATTERN = re.compile(r'"includedFrom": \{\s*"file": "(?:[^"\\]|\\.)*"\s*\}|"file": "((?:[^"\\]|\\.)*)"')
# The same, with a location's line (alternative 3).
LOCATION_PATTERN = re.compile(r'"includedFrom": \{\s*"file": "(?:[^"\\]|\\.)*"\s*\}|"file": "((?:[^"\\]|\\.)*)"'
                              r'|"line": (\d+)')
HEAD_KIND = re.compile(r'\n      "kind": "([A-Za-z]+)"')
HEAD_NAME = re.compile(r'\n      "name": "((?:[^"\\]|\\.)*)"')
HEAD_LIMIT = 16384


def top_level_spans(text: str) -> Iterator[tuple[int, int]]:
    """Yields (begin, end) of each child of the translation unit node: text[begin:end] is one JSON
    object. The dump's first line is the translation unit's own `{`."""
    inner = text.find('\n  "inner": [')
    if inner < 0:
        return
    position = inner
    while True:
        start = text.find(NODE_START, position)
        if start < 0:
            return
        begin = start + 5  # the '{' after the newline and four spaces
        end = text.find(NODE_END, begin)
        if end < 0:
            raise ValueError('unterminated top-level node at offset %d' % begin)
        end += len(NODE_END)
        yield begin, end
        position = end


def head_kind(text: str, begin: int, end: int) -> str:
    match = HEAD_KIND.search(text, begin - 1, min(end, begin + HEAD_LIMIT))
    return match.group(1) if match else ''


def head_name(text: str, begin: int, end: int) -> str:
    """The node's own name (indent six), or '' for an unnamed node."""
    limit = min(end, begin + HEAD_LIMIT)
    match = HEAD_NAME.search(text, begin - 1, limit)
    if match is None:
        return ''
    # A name inside the loc or range block sits deeper; indent six is the node's.
    return json.loads('"' + match.group(1) + '"')


def last_location(text: str, begin: int, end: int, current: tuple) -> tuple:
    """The (file, line) state after the span: the last location file and line written in it."""
    file, line = current
    for match in LOCATION_PATTERN.finditer(text, begin, end):
        if match.group(1) is not None:
            file = json.loads('"' + match.group(1) + '"')
        elif match.group(2) is not None:
            line = int(match.group(2))
    return file, line


def last_file(text: str, begin: int, end: int, current: str) -> str:
    """The file state after the span: the last location file written in it, else `current`."""
    return last_location(text, begin, end, (current, 0))[0]


def own_location(node: dict, current: tuple) -> tuple:
    """(file, line) a decoded node is declared at: its location's expansion (a macro-made
    declaration belongs to the header and line that invoke the macro), else its own location,
    else the state before it."""
    location = node.get('loc') or {}
    file, line = current
    if 'spellingLoc' in location or 'expansionLoc' in location:
        for part in ('spellingLoc', 'expansionLoc'):
            item = location.get(part) or {}
            file = item.get('file', file)
            line = item.get('line', line)
        return file, line
    return location.get('file', file), location.get('line', line)


def range_end(node: dict, location: tuple) -> tuple:
    """(file, line) where a node's range ends (an @interface's @end), replaying the elision from
    its own location (the last one written before the range)."""
    file, line = location
    span = node.get('range') or {}
    for part in ('begin', 'end'):
        item = span.get(part) or {}
        pieces = [item.get('spellingLoc') or {}, item.get('expansionLoc') or {}] \
            if ('spellingLoc' in item or 'expansionLoc' in item) else [item]
        for piece in pieces:
            file = piece.get('file', file)
            line = piece.get('line', line)
    return file, line


def own_file(node: dict, current: str) -> str:
    """The file of own_location."""
    return own_location(node, (current, 0))[0]


class FileTracker:
    """Replays clang's location elision over a sequence of spans."""

    def __init__(self) -> None:
        self.current = ''
        self.location = ('', 0)

    def node_file(self, node: Optional[dict]) -> str:
        return self.node_location(node)[0]

    def node_location(self, node: Optional[dict]) -> tuple:
        if node is None:
            return self.location
        return own_location(node, self.location)

    def advance(self, text: str, begin: int, end: int) -> None:
        self.location = last_location(text, begin, end, self.location)
        self.current = self.location[0]


def walk_location(node: dict, current: tuple) -> tuple:
    """The (file, line) state after a decoded node, walking it in text order (used for nested
    declarations inside an `extern "C"` block, where the indent rule does not apply)."""
    state = list(current)

    def visit(value: object) -> None:
        if isinstance(value, dict):
            for key, item in value.items():
                if key == 'includedFrom':
                    continue
                if key == 'file' and isinstance(item, str):
                    state[0] = item
                    continue
                if key == 'line' and isinstance(item, int):
                    state[1] = item
                    continue
                visit(item)
        elif isinstance(value, list):
            for item in value:
                visit(item)

    visit(node)
    return state[0], state[1]


def walk_files(node: dict, current: str) -> str:
    return walk_location(node, (current, 0))[0]


def iter_located(text: str, wanted) -> Iterator[tuple[dict, str, int]]:
    """Yields (node, file, line) for every top-level node `wanted(kind, name)` accepts, and for the
    children of `extern "C"` blocks (LinkageSpecDecl), nested ones too, decoded and walked in order."""
    def children(block: dict, current: tuple) -> Iterator[tuple[dict, str, int]]:
        # The block's own location comes first in the text, so its first child may elide the file.
        state = walk_location({key: value for key, value in block.items() if key != 'inner'}, current)
        for child in block.get('inner', []):
            if child.get('kind') == 'LinkageSpecDecl':
                yield from children(child, state)
            elif wanted(child.get('kind', ''), child.get('name', '')):
                yield (child,) + own_location(child, state)
            state = walk_location(child, state)

    tracker = FileTracker()
    for begin, end in top_level_spans(text):
        kind = head_kind(text, begin, end)
        if kind == 'LinkageSpecDecl':
            yield from children(json.loads(text[begin:end]), tracker.location)
            tracker.advance(text, begin, end)
            continue
        name = head_name(text, begin, end)
        if wanted(kind, name):
            node = json.loads(text[begin:end])
            yield (node,) + tracker.node_location(node)
        tracker.advance(text, begin, end)


def iter_nodes(text: str, wanted) -> Iterator[tuple[dict, str]]:
    """iter_located without the line."""
    for node, file, _ in iter_located(text, wanted):
        yield node, file
