# XML reader and writer

Header: `include/stxlib/xml.hpp`. Target: `stxlib::algorithms`.
Namespace: `stxlib::xml`. Tests: `tests/xml_tests.cpp`,
`tests/xml_bounded_tests.cpp`, `tests/xml_bounded_refusal_tests.cpp`.

A bounded XML reader that builds a flat document, and a writer whose output
is deterministic. GUI.Forms' `read_xml` and `write_xml` are thin adapters
over it, and Plan Paint reads and rewrites SVG with it.

## When to use it

- Reading XML your own program wrote (forms, settings, manifests): use the
  **strict** mode.
- Reading XML other programs wrote, SVG above all: use the **lenient**
  mode.
- Writing XML that a strict read gives back byte for byte: use `Writer`.
- Reading or writing with no allocation at all, for a hardened build: use
  `Storage` and the bounded `Writer` ([bounded memory](../XML.md)).

## What it reads

UTF-8 only. A UTF-8 byte order mark is skipped; UTF-16 and UTF-32 are
refused. Elements, attributes, character data, the five predefined
entities, numeric character references and comments (read and dropped).
The optional `<?xml ...?>` declaration is checked. No external entity is
ever fetched, and there is no namespace processing: `:` is a name
character, and a namespace declaration is an ordinary attribute.

**Strict** (the default) refuses a DTD, processing instructions other than
the declaration, and CDATA sections. An element holds child elements or
text, never both; whitespace between child elements is dropped.

**Lenient** adds exactly five relaxations, each bounded:

1. One DOCTYPE in the prolog is read but not interpreted, except for
   internal general entities (`<!ENTITY name "value">`, as Illustrator
   writes for its namespace URIs). Those are expanded as plain text where
   they are referenced, and never nest: a value holding `<`, `%` or a named
   reference is refused (`entity_refused`), as are parameter, external and
   unparsed entities and more than `declared_entity_ceiling` (64)
   declarations. All expansions together count against
   `Limits::maximum_expansion_bytes`, so an entity bomb cannot grow the
   document.
2. Processing instructions are skipped wherever a comment may appear.
3. CDATA sections are character data.
4. Mixed content is kept: text beside child elements is a text node, in
   document order.
5. The declaration's encoding label is read but not checked; the bytes must
   still be UTF-8. Version "1.1" is read by the XML 1.0 rules.

Everything else is as strict.

## Guarantees

- **Memory.** Every limit in `Limits` is checked before the storage it
  guards is used. The reader never reads past its input. `read()` sizes its
  arena once to the input and grows the node and attribute tables within
  the limits. `Storage::read()` allocates nothing.
- **No recursion.** The reader keeps one frame per open element in explicit
  storage, at most `maximum_depth` (and never more than `depth_ceiling`,
  1024). Querying, walking (`Walk`), destroying and writing do not recurse
  either.
- **Flat document.** Every element and text node is one entry of one array,
  in document order; every decoded name, value and text lives in one arena
  no larger than the input (plus expansions in lenient mode).
- **Determinism.** The writer puts attributes in the order given, uses LF
  line ends and fixed escaping, so writing what a read returned reproduces a
  written document byte for byte.
- **Failure.** A read returns its document or a `ReadFailure`: an `Error`
  and the `SourcePosition` (byte offset, line and column) where it was
  found. Nothing throws. A writer keeps its first failure and ignores later
  calls; `finish()` reports it.

## Default limits

| `Limits` field | Default |
|---|---|
| `maximum_input_bytes` | 4 MiB |
| `maximum_depth` | 64 |
| `maximum_elements` | 65,536 |
| `maximum_attributes_per_element` | 64 |
| `maximum_name_bytes` | 256 |
| `maximum_value_bytes` | 64 KiB (one value, text node, comment, DOCTYPE or processing instruction) |
| `maximum_expansion_bytes` | 64 KiB (lenient mode, all expansions together) |

## Example: read an SVG's size

```cpp
#include <stxlib/xml.hpp>

stxlib::xml::Limits limits{};
stxlib::xml::ReadResult result =
    stxlib::xml::read(stxlib::View<char>(bytes, byte_count), limits, stxlib::xml::ReadMode::lenient);
if (result.failed()) {
    const stxlib::xml::ReadFailure& failure = *result.error();
    report(stxlib::xml::error_name(failure.error), failure.position.line, failure.position.column);
    return;
}
const stxlib::xml::Document& document = *result.document();
const stxlib::xml::NodeRef root = document.root();
const stxlib::Optional<stxlib::TextView> width = document.find_attribute(root, stxlib::TextView("width"));
```

To visit every element below the root without recursion:

```cpp
stxlib::xml::Walk walk(document, root);
for (stxlib::xml::WalkStep step = walk.next(); step.event != stxlib::xml::WalkEvent::finished;
     step = walk.next()) {
    if (step.event == stxlib::xml::WalkEvent::start_element) visit(document.name(step.node), step.depth);
}
```

## Editing in place

Each element and attribute can record where it was written
(`ElementLocation`, `AttributeLocation`: byte offsets into the input), so
an editor can change one attribute's text and leave the rest of the file as
it was. `read()` always records them; a `Storage` records them when its
limits ask (`StorageLimits::locations`).

## Limits

- No namespaces, no DTD validation, no external entities, no XInclude.
- An attribute value or text node is at most `maximum_value_bytes`.
- A document lent by a `Storage` is valid only until that storage's next
  read or reset; queries on a stale one fail as requirements.
- In a build with `STXLIB_XML_BOUNDED_ONLY` (on by default with the
  fixed-region allocator), `read()` and the `Utf8String` writer are not
  declared.
