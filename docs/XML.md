# stxlib::xml: bounded memory

`include/stxlib/xml.hpp` describes the reader's subset, its two modes and
its limits. This page covers reading and writing in fixed memory: how to
size it, and what each failure means. Hardened builds use only this form.
The owner set the requirement on 2026-11-29: "the xml implementation would
need to have its own memory and be pre-allocated and never use more than
that."

## One reader, two ways to hold a document

| | `read()` | `Storage::read()` |
|---|---|---|
| Tables | owned by the document, grown through STXlib's allocator | carved from one block the caller gives once |
| Allocation per read | the arena once, nodes and attributes by doubling, one frame table | none |
| A table is full | it grows (`out_of_memory` if refused) | that table's named failure |
| Document lifetime | its own | until the storage's next read or reset |
| Bounded-only build | not declared | available |

Both run the same reader (`src/algorithms/xml/reader.cpp`). The reader
fills tables it is handed and never allocates. When a table is full, it
asks a growth hook. `read()` passes a hook that allocates
(`allocating.cpp`); `Storage::read()` passes none.

## Sizing

A `Storage` holds six tables, each sized by one field of `StorageLimits`:

| Field | Holds | Bytes per entry (64-bit) |
|---|---|---|
| `maximum_nodes` | elements and text nodes together (at least 1) | 48 |
| `maximum_attributes` | attributes of all elements together | 32 |
| `locations` | where each node and attribute was written, if asked for | +40 per node, +24 per attribute |
| `maximum_depth` | open elements (1 to `depth_ceiling`) | 24 |
| `maximum_arena_bytes` | decoded names, values and text | 1 |
| `maximum_entity_bytes` | lenient mode: decoded DOCTYPE entity values (0 refuses entity declarations) | 1 |

`storage_bytes(limits)` is `constexpr`. It returns the block size: each
table rounded up to `storage_alignment` (16), in the order above, with
locations placed after the attributes. It returns 0 when the limits are
invalid or the total does not fit in `usize`. Static storage needs no
code at start-up:

```cpp
constexpr stxlib::xml::StorageLimits form_storage{
    .maximum_nodes = 4096, .maximum_attributes = 8192, .maximum_arena_bytes = 256 * 1024,
    .maximum_depth = 64, .maximum_entity_bytes = 0, .locations = false};
constinit stxlib::xml::StorageBlock<stxlib::xml::storage_bytes(form_storage)> form_block{};
stxlib::xml::Storage forms{};
// at start-up, once:
if (forms.set_up(form_block.bytes, sizeof(form_block.bytes), form_storage) != stxlib::xml::SetUp::accepted) { ... }
```

`storage_limits_for(limits, mode)` returns storage that refuses nothing
`read()` would accept under the same `Limits`. Each bound is the largest
an accepted document can need:

- nodes: twice `maximum_elements` in strict mode, three times in lenient
  mode, and never more than `maximum_input_bytes`;
- attributes: `maximum_elements` times `maximum_attributes_per_element`,
  and never more than a quarter of the input;
- arena: the input, plus `maximum_expansion_bytes` in lenient mode;
- entity text: the input in lenient mode, else 0;
- locations: on.

Setting up storage starts the arrays without filling their reserved
capacity. Each read constructs its entries as it publishes them. The
workspace is separate from the input. Leave `locations` off when only
decoded values and tree structure are needed. Reader diagnostics still
include their line, column and byte offset.

These bounds are generous. A caller that knows its documents (the
deepest shipped GUI.Forms document is 5 levels deep) states smaller
limits, and the failures below tell it when a document does not fit.

A bounded writer takes one block of
`writer_storage_bytes(maximum_depth, output_bytes)`: a frame table (40
bytes per level), then the text.

## Failures

`Storage::set_up` answers `SetUp`, and a refusal leaves the storage
unchanged:

| Answer | Why |
|---|---|
| `accepted` | the storage is ready |
| `refused_invalid_limits` | `storage_limits_valid` is false, or the size does not fit in `usize` |
| `refused_too_small` | the block is null or shorter than `storage_bytes(limits)` |
| `refused_misaligned` | the block is not aligned to `storage_alignment` |
| `refused_already_set_up` | storage is set up only once |

A read returns its document or a `ReadFailure`: the `Error`, and the
`SourcePosition` where the limit was reached. A read never returns a
truncated document. The storage errors:

| Error | Meaning | Position |
|---|---|---|
| `storage_not_ready` | the storage was never set up, or a bounded writer's block is null, misaligned or too small for its frames | start of input |
| `invalid_limits` | the read's `maximum_depth` is 0, above `depth_ceiling`, or above the storage's | start of input |
| `node_storage_exceeded` | one node more than `maximum_nodes` | where that node is made: after an element's name, or at the tag that ends a text run |
| `attribute_storage_exceeded` | one attribute more than `maximum_attributes` | after that attribute's value |
| `arena_storage_exceeded` | one decoded byte more than `maximum_arena_bytes` | at the byte that would not fit |
| `entity_storage_exceeded` | one entity byte more than `maximum_entity_bytes` | in the entity's value |
| `output_storage_exceeded` | the writer's next piece does not fit its block; the output so far is a prefix made of whole pieces | (writer) |
| `generation_exhausted` | the storage's generation counter is spent | start of input |

All of `Limits` still applies: `depth_exceeded`, `element_limit_exceeded`,
`value_too_long` and the rest mean what they mean for `read()`.

## Lifetimes and reuse

A storage has two states: not set up, and ready. Every read and every
`reset()` starts a new generation. A document lent by the storage keeps
the generation it was read in. A query on a stale document fails as a
requirement, and `Document::current()` says whether it is stale. A failed
read also starts a new generation, and nothing carries over from one read
to the next, so a storage is reused after a failure exactly as after a
success. The storage must outlive its documents. It is not synchronized.

## No allocation by accident

The CMake option `STXLIB_XML_BOUNDED_ONLY` is on by default with the
fixed-region allocator (`STXLIB_MINMALLOCPP_FIXED_REGION`). It removes
`read()` and the `Utf8String` writer from the library and from `xml.hpp`,
as a public compile definition. A call to either one is then a compile
error, not a failure at run time. Two kinds of ctest check this:

- `stxlib_xml_bounded_only_*` compile a consumer under the define. Its
  bounded uses compile, and each allocating call fails to compile.
- `stxlib_xml_bounded_surface` compiles the bounded core (reader,
  document, writer, storage, characters) on its own and lists the symbols
  its objects leave undefined
  (`tools/object_surface/xml_bounded.toml`). The only ones allowed are
  STXlib's requirement report and the compiler's helpers. No allocator
  call is among them, so no path through a bounded read or write can
  allocate.

## Walking without copies

`Walk` is a pull cursor over an element and everything below it. It
reports `start_element`, `text`, `end_element`, and finally `finished`.
Each step takes constant time, uses no storage and does not recurse,
because every node records its parent. `skip_content()` passes over the
content of the element whose start was just reported. `Writer::copy` is
built on `Walk`. Hardened consumers can read the flat document this way
directly, without building a tree of their own.

`DepthWalk<Limit>` gives the same steps with a typed depth, `Depth<Limit>`,
which only the walk mints. A `DepthStack<Element, Limit>` (one entry per
open element, 0 to `Limit`) is indexed only by it, so a parent stack in
fixed storage cannot be written past its end. The bound comes from the
document: `Document::depth()` is its deepest element, and a `DepthWalk`
refuses (`refused()`, then `finished`) a document deeper than `Limit`, once,
at construction. A consumer that reads with `maximum_depth <= Limit` is
never refused.
