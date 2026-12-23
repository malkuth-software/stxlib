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
includer and are skipped.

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


def last_file(text: str, begin: int, end: int, current: str) -> str:
    """The file state after the span: the last location file written in it, else `current`."""
    result = current
    for match in FILE_PATTERN.finditer(text, begin, end):
        if match.group(1) is not None:
            result = json.loads('"' + match.group(1) + '"')
    return result


def own_file(node: dict, current: str) -> str:
    """The file a decoded node is declared in: its location's expansion file (a macro-made
    declaration belongs to the header that invokes the macro), else its own `file`, else the
    file state before it."""
    location = node.get('loc') or {}
    state = current
    if 'spellingLoc' in location or 'expansionLoc' in location:
        spelling = location.get('spellingLoc') or {}
        if 'file' in spelling:
            state = spelling['file']
        expansion = location.get('expansionLoc') or {}
        if 'file' in expansion:
            state = expansion['file']
        return state
    return location.get('file', state)


class FileTracker:
    """Replays clang's location elision over a sequence of spans."""

    def __init__(self) -> None:
        self.current = ''

    def node_file(self, node: Optional[dict]) -> str:
        if node is None:
            return self.current
        return own_file(node, self.current)

    def advance(self, text: str, begin: int, end: int) -> None:
        self.current = last_file(text, begin, end, self.current)


def walk_files(node: dict, current: str) -> str:
    """The file state after a decoded node, walking it in text order (used for nested
    declarations inside an `extern "C"` block, where the indent rule does not apply)."""
    state = current

    def visit(value: object) -> None:
        nonlocal state
        if isinstance(value, dict):
            for key, item in value.items():
                if key == 'includedFrom':
                    continue
                if key == 'file' and isinstance(item, str):
                    state = item
                    continue
                visit(item)
        elif isinstance(value, list):
            for item in value:
                visit(item)

    visit(node)
    return state


def iter_nodes(text: str, wanted) -> Iterator[tuple[dict, str]]:
    """Yields (node, file) for every top-level node `wanted(kind, name)` accepts, and for the
    children of `extern "C"` blocks (LinkageSpecDecl), nested ones too, decoded and walked in order."""
    def children(block: dict, current: str) -> Iterator[tuple[dict, str]]:
        # The block's own location comes first in the text, so its first child may elide the file.
        state = walk_files({key: value for key, value in block.items() if key != 'inner'}, current)
        for child in block.get('inner', []):
            if child.get('kind') == 'LinkageSpecDecl':
                yield from children(child, state)
            elif wanted(child.get('kind', ''), child.get('name', '')):
                yield child, own_file(child, state)
            state = walk_files(child, state)

    tracker = FileTracker()
    for begin, end in top_level_spans(text):
        kind = head_kind(text, begin, end)
        if kind == 'LinkageSpecDecl':
            yield from children(json.loads(text[begin:end]), tracker.current)
            tracker.advance(text, begin, end)
            continue
        name = head_name(text, begin, end)
        if wanted(kind, name):
            node = json.loads(text[begin:end])
            yield node, tracker.node_file(node)
        tracker.advance(text, begin, end)
