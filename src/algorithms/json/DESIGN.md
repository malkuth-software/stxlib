# stxlib::json design (2026-12-05)

## Inputs

The owner, 2026-12-05: "we do need our own JSON reader in stx_json. let's
build our own optimal one. i want it to be fast and as good, as certifiable
as our xml and svg reader algorithms." The rule of one canonical parser per
format, as with XML (`stxlib::xml`) and SVG (`stx_svg`). The bar is
`stxlib::xml`: a flat document, bounded memory, named refusals, fuzzing.
The owner's rulings the same day: the reader core lives in STXlib beside
`stxlib::xml`, with stx_json as its standard-typed public package ("this
mirrors how we handled conv"), and there is exactly one JSON parser: stx_mcp's
reader, the web interface's reader and GUI.Forms' `detail::read_json` all
read through the core.

## What the consumers need (read at the 2026-12-05 checkpoints)

| Consumer | Input | Needs |
|---|---|---|
| GUI.Forms `detail::read_json` (theme manifests; MCP tool arguments and schemas; the attach protocol; the Gallery's model tools page) | untrusted, small to medium | the whole value to walk by name and index; numbers as text; repeated names, U+0000 and byte order marks refused; each defect named at its first byte |
| STXlib `stxlib::JsonDocument` (stx_mcp) | MCP messages, one per line | the whole value; exact request ids; a writer for replies on one line |
| STXlib `stxweb` (the appliance's web interface, `runtime/web`) | requests up to 40 KiB | a tape, no allocation, no STXlib library (it links the core's two sources alone), integers only |
| Program tools (`ModelToolCall::arguments_json`) | the model's arguments | a public reader in standard types |

Nobody streams: every consumer reads a whole message and then walks it.

## Where it lives

- `include/stxlib/json_tape.hpp`, `src/algorithms/json/tape_reader.cpp`,
  `number.cpp`, `scan.hpp`, `pow5_table.inc`: the core. It needs only
  `stxlib/types.hpp` and calls no allocator, host or STXlib state, so the web
  interface compiles these two sources into its static program.
- `include/stxlib/json.hpp`, `document.cpp`, `allocating.cpp`, `writer.cpp`:
  `JsonDocument` (queries in STXlib's types), `JsonReader` (caller blocks;
  picks the kernels by `stxlib::simd::selected_level`), the allocating
  `read()` (two blocks from STXlib's allocator) and `JsonWriter`.
- stx_json (the stx repository): the same queries in standard types; its
  `read()` allocates its blocks with `new` so its bounded-memory test can
  count them.

## Decisions

1. **Form: a flat value tape (a document), no streaming reader.** One
   16-byte node per value and per member name, in document order; children
   linked by index; a container records its subtree's end, so skipping it
   is one step. Strings decode in place in the document's own copy of the
   input. Memory is the input's bytes plus one node per value, whatever the
   shape: no per-value allocation, no recursion anywhere (reading, queries,
   `Writer::copy`, destruction).
2. **Scanner: a scalar state machine with two vector kernels**, not a SIMD
   structural index. The state machine is the part a reviewer must prove; it
   stays one flat loop of four states. The two places where bytes are
   consumed in bulk are kernels with a scalar reference and a 128-bit form
   (SSE2, NEON), picked by `stxlib::simd::selected_level()`:
   copy-and-count (prepare) and the string run (the reader). A full
   structural index (simdjson's stage 1) was not built: it would need its own
   proof of the quote and escape carry across blocks, and every consumer's
   documents are small enough that the string run dominates. Both forms
   give identical documents; the fuzz target compares them on every input.
   The choice is to be confirmed by `stx_json_bench` in the stx repository.
3. **Numbers kept as text, read on demand, exactly.** A read checks the
   grammar only. `integer()`/`unsigned_integer()` read a number written
   without fraction or exponent exactly to 64 bits or answer none.
   `number()` is correctly rounded including subnormals (Clinger's exact
   path, then Eisel-Lemire with a 128-bit power-of-five table, then exact
   big integers for long significands; `src/number.hpp`). Request ids and
   other exact values pass through `number_text()` and
   `Writer::number_text()` unchanged.
4. **UTF-8 and escapes.** UTF-8 only, well-formed (Unicode 15 table 3-7);
   a byte order mark is refused (RFC 8259 8.1 allows refusing it, and one
   form per text is simpler to certify); non-ASCII outside strings is a
   syntax error. Escaped surrogates must pair. An escaped U+0000 is accepted
   (RFC 8259) unless `Options::refuse_nul` (GUI.Forms sets it).
5. **Repeated names: refused by default** (`Options::duplicates`), checked
   pairwise as each name is read in an object of up to eight members, and
   for a larger object by sorting its names when it closes (O(m log m), no
   hash an input could flood). `Duplicates::keep` is the RFC's latitude.
6. **Limits, each a named refusal**: input bytes (and 2^32 - 2 at most, so
   offsets fit 32 bits), depth (ceiling 1024), values, members per
   container, string bytes once decoded, number text bytes. The defaults
   are generous (64 MiB, 512, 2^24, 2^24, 16 MiB, 4096); callers set theirs.

## The node bound

A parse of an n-byte input, valid or not, writes at most
min(1 + B, (n + 1 + depth) / 2 + 1, 2 * values + 1) nodes, where B counts
the input's '[', '{', ',' and ':' bytes (prepare counts them while copying):

- every node but the root is written just after reading one of those bytes
  (a container's first child after its opener, every later child after ','
  and every member value after ':');
- with N nodes, C containers opened of which Cc closed, and O nodes written
  after ',' or ':', every scalar and name takes at least one byte of its
  own, every container its opener and, if closed, its closer, and every one
  of the O nodes its separator: n >= (N - C) + C + Cc + O, and
  N <= 1 + C + O, so N <= (n + 1 + (C - Cc)) / 2, with C - Cc at most the
  depth limit;
- a name is only written before its value, so names <= values + 1.

The node block is sized from that bound before the read starts, so the
read never grows anything. `json_read_bytes_bound()` states the most any input
of a size can make `read()` allocate; `tests/json_memory_tests.cpp` holds
hostile inputs to it with a counting allocator.

## Certification record

| Proof | Where | State |
|---|---|---|
| JSONTestSuite y_ (all read), n_ (all refused), i_ (each decision recorded) | stx: `stx_json/tests/json_suite_tests.cpp` | written; runs when `stx_json/third_party/JSONTestSuite` is vendored |
| RFC 8259, production by production over the byte range | stx: `stx_json/tests/json_rfc8259_tests.cpp` | written |
| Refusals at their first byte, limits, in-place decoding at every kernel alignment, repeated names, the tape | stx: `stx_json/tests/json_reader_tests.cpp` | written |
| Caller blocks, misuse, block too small; the MCP subset's old cases | STXlib: `tests/json_tests.cpp` | written |
| Correct rounding | STXlib: `tests/json_number_tests.cpp`; the algorithm's model agreed with Python's `float()` on 600,000 texts | model checked; C++ written |
| Writer escapes, structure, numbers, copy stability | stx: `stx_json/tests/json_writer_tests.cpp`; STXlib: `tests/json_tests.cpp` | written |
| Kernel sets agree; read, write, read again is stable | STXlib: `fuzz/json_fuzz.cpp`; stx: `stx_json/fuzz/json_read_fuzz.cpp` (libFuzzer, and standalone ctests) | written |
| Bounded memory | stx: `stx_json/tests/json_memory_tests.cpp` (within, and a death case below the bound) | written |
| The web interface's rules over the core | STXlib: `runtime/web/test/test_web.cpp` (exhaustive short texts, the known refusals) | written |
| Speed against yyjson and simdjson on twitter, citm_catalog, canada | stx: `stx_json/tools/json_bench.cpp` | written; not run |

The i_ decisions, in short: numbers are accepted (their range is the
query's); lone or reversed escaped surrogates are refused
(invalid_unicode_escape); anything not well-formed UTF-8, UTF-16 included,
is refused; 500 nested arrays read under stx_json's default depth (512); a
byte order mark is refused. The suite test gives each case its reason.
