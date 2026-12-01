# stx_hash's table as a graph: entries, exits, leaves and cycles

The method is the allocator's (`proofs/stx_minmallocpp_graph.md`), as applied to the B-tree in `proofs/stx_btree_graph.md`. This file traces `stx_hash::LinearTable` (`src/algorithms/stx_hash/linear_table.hpp`) and the two indexes over it (`src/algorithms/stx_hash/index_core.hpp`, which `HashIndex` and `HashTextIndex` in `src/algorithms/hash_map.cpp` hold behind a pointer). It is read off the source at the commit that carries it and must be kept in step with it. The tests of section 7 ran on the M4 on 2026-12-01 and pass, in Release and under address and undefined-behaviour sanitizers.

Written by the code's author, so it is a statement of what the code is meant to keep and where that is checked, not an independent audit.

Three kinds of fact, each with its own check:

| Kind | Example | Check |
|---|---|---|
| Shape | which exits exist; what a refusal has written | this file, by reading |
| Local | a cell number is inside its segment; a shift is below the width | the lemmas of section 4 and the static assertions they name |
| Carried state | every entry is in its hash's cell; the two overflow facts | checked after every step of `tests/stx_hash/linear_table_test.cpp` |

The call graph has no cycle: no recursion, no virtual call. The only code outside the component that runs inside it is the caller's probe (`same`, `overflow_query`, `overflow_key`), which reads and cannot fail.

## 1. The structure in one paragraph

Entries live in cells of `Capacity` places (ten in production; two cache lines). A cell is found from the low bits of its key's hash: with 2^level + split cells, the low `level` bits, or the low `level + 1` bits when that number is below `split`. Cells live in segments picked by floor(log2) of the cell's number, in a fixed table of at most 32 segment pointers, so no cell ever moves. An insertion that takes the load past `SplitLoad` entries a cell splits cell `split` into itself and cell 2^level + split by one hash bit. An entry whose cell is full lives in an ordered map (stx_btree's unsync map) keyed by the bit-reversed hash (then the key's bytes, for text), and its cell is flagged.

## 2. Entries and leaves

| Entry | Changes the table |
|---|---|
| `find(hash, probe)` | no |
| `insert_absent(hash, value, stored)` | yes |
| `erase(hash, probe)` | yes |
| `clear`, destruction, move assignment | yes |

Calls that leave the component: the `Blocks` parameter's `allocate` and `release` (segments), the overflow map's calls (which reach `Blocks`' page calls, `memcpy`, `memmove`), `memset` for a new cell and the first segment, and the probe. None can unwind.

## 3. Exits

"Writes" means writes to cells, the segment table, the counters and the overflow map.

### 3.1 `find`

| Exit | Condition | Writes | Result |
|---|---|---|---|
| F1 | no segment yet | none | absent |
| F2 | a place in the cell holds the hash and the probe calls it the same | none | its value |
| F3 | the cell is not flagged | none | absent |
| F4 | the cell is flagged | none | the overflow map's answer |

### 3.2 `insert_absent`

Precondition: `find` does not find the key. The facades call `find` first.

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| A1 | no segment yet and the allocator gives none | none | refused |
| A2 | the cell has room | the entry; the count; then at most one split (3.4) | inserted |
| A3 | the cell is full and the overflow map takes the entry | the map entry; the cell's flag; the count; then at most one split | inserted |
| A4 | the cell is full and the overflow map is refused a page | none (the map reserves before it changes; `proofs/stx_btree_graph.md`, exit I5: it may shorten the prefix it records as shared, which changes no entry) | refused |

A1 is preceded by nothing. A first segment that was had (zeroed, holding no entry) stays when a later step of the same call is refused: that is the allocator's "a commit made on the way stays", and it changes no answer.

### 3.3 `erase`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| E1 | no segment yet | none | absent |
| E2 | found in the cell | the last entry moved into its place; the count; if the cell is flagged, a refill (3.5) | removed |
| E3 | not in the cell, and the cell is not flagged | none | absent |
| E4 | not in the cell, flagged, not in the overflow map | none | absent |
| E5 | in the overflow map | the map entry removed; the count; the cell's flag set again from one lookup | removed |

Removal never allocates, so it has no refusal.

### 3.4 The split (`grow_one_step`)

Runs after an insertion that stood. It does nothing when the load is at or below `SplitLoad` a cell, when the table is at its largest (2^31 cells), or when the next segment is needed and cannot be had (its size is not representable, or the allocator refuses): the table then stays denser and every answer stays right. Otherwise: the new cell is zeroed; the old cell's entries whose next hash bit is set move to it; `split` advances (and `level`, when the round ends); and if the old cell was flagged, both cells are refilled.

### 3.5 The refill

While the cell has room: take the least overflow entry in the cell's range, if any, out of the map and into the cell. Then set the flag by whether the range still holds an entry. At most `Capacity` entries move.

## 4. Lemmas

C is `Capacity`; h is the overflow map's height.

**T1 (a cell's address is inside its segment).** Cell numbers are below 2^level + split ≤ 2^(level+1). `cell_at` sends a number below 2^F to segment 0 (2^F cells) and a number n ≥ 2^F to segment floor(log2 n) − F + 1 at offset n − 2^floor(log2 n), which is below the segment's 2^floor(log2 n) cells. A segment is allocated before the first split that makes a cell in it (`grow_one_step` reaches cell 2^level + split only after `segments_[level − F + 1]` is non-null). *Check:* the sanitizer runs of the test, whose random run grows the table to about 2,000 cells.

**T2 (masks and shifts fit).** `level` is at most 30 (`maximum_level`; a split is refused beyond it), so `2 << level` fits 32 bits. A cell's match mask has one bit a place and `Capacity` ≤ 31 (static assertion), so `1 << count` fits. A range's width shifts by `depth` in 1 .. 31; depth 0 is handled apart.

**T3 (one cell a hash, at every moment).** `address_of` is a function of the hash and (`level`, `split`). A split changes the address of exactly the hashes in cell `split` whose bit `level` is set, and moves exactly those entries, before `split` advances. *Check:* "an entry is in its hash's cell", after every step.

**T4 (the overflow range of a cell is contiguous, and splits it in two).** A cell that uses d hash bits holds the hashes whose low d bits are its number. Reversed, those are the 64-bit keys whose top d bits are the number's reversal: one interval, [reverse(number), reverse(number) | (all ones >> d)]. The two cells a split makes take that interval's lower and upper halves, in some order. *Check:* "an overflow entry lies in its cell's range" (the Python model), and the two facts below in the C++ test.

**T5 (the two overflow facts).** After every operation: (a) an overflow entry belongs to a full cell; (b) a cell is flagged exactly when the overflow map holds an entry of it.
- *Insertion:* an entry goes to the map only from a full cell, which is then flagged.
- *Removal from a cell:* the cell is refilled, so it is full again or its range is empty and its flag is cleared.
- *Removal from the map:* the cell stays full; the flag is set from a lookup of the range.
- *Split:* both new cells are refilled, each to full or to an empty range.

*Check:* both facts, after every step of every enumerated sequence.

**T6 (a lookup is exact).** A key's entry is in its cell or, if the cell is full, possibly in the map (T5a's converse: an entry not in its cell is in the map, and its cell is flagged by T5b). `find` looks in the cell and, only when it is flagged, in the map. For 64-bit keys equal hashes are equal keys (`mix64` is a bijection: each step inverts; the test inverts it). For text keys the probe compares bytes in the cell, and the map's key is the reversed hash and then the bytes, so two keys with one hash are different map keys. *Check:* every model key is found and every absent key is not, including text keys that share a present key's whole hash.

**T7 (nothing is linear).** No loop's bound depends on the number of entries, except `clear` and destruction (section 5).

## 5. Cycles and their bounds

| Loop | Bound |
|---|---|
| a cell's low words compared (`matches`) | C, fixed at compile time, no exit on data |
| candidates confirmed | the places whose low word matched: at most C, one in practice |
| entries shared out in a split | C |
| refill | C entries, each one map lookup and one map removal, then one lookup |
| a map lookup, insertion or removal | the B-tree's bounds (`proofs/stx_btree_graph.md`, section 6) |
| segments released (`clear`, destruction) | at most 32 |
| the facades' teardown of text records | every slot once |

**Worst-case work per operation:**

| Operation | Cells read or written | Overflow-map operations |
|---|---|---|
| `find` | 1 | at most 1 lookup, and only from a full cell that lacks the key |
| `insert_absent` | 1, then at most 2 more in a split | at most 1 insertion; in a split, at most 2 C removals and 2 C + 2 lookups |
| `erase` | 1 | at most 1 removal and 2 lookups |

A map operation reads about h nodes, and at worst about 100 h^2 for an insertion or removal that splits or merges up to the root; h is at most 12 for 2^32 entries. With keys chosen to share a cell, every operation on them costs one such map operation: a logarithm, never a scan, and the table itself does not grow for them.

The one cost outside these bounds is the allocator's, for a new segment (one block of 2^level cells, left untouched), a map page, or a long text key's block.

## 6. The indexes (`index_core.hpp`)

An index is a table and a slot ledger: `slot_end`, and a list of erased slots threaded through one record a slot. Records live in `LogSegments` (the same two-level rule), so they never move.

| Call | Order of steps | What a refusal leaves |
|---|---|---|
| `insert` | `find`; pick the slot (the first erased one, or a new one whose record is made reachable); for text, copy the key into the record or a block; `insert_absent`; `slot_end` rises only when the insertion stands | the erased list and `slot_end` are as they were (a slot taken from the list is put back at its head), and a long key's block is given back |
| `erase` | the table's `erase`; give back a long key's block; put the slot on the erased list | no refusal |
| `find`, `key_at`, `slot_in_use` | read only | |

**L1 (every slot below `slot_end` has a written record).** A slot is first used by an insertion that stood, which writes its record before raising `slot_end`. So the teardown, `slot_in_use` and `key_at` never read an unwritten record.

**L2 (a text key's bytes outlive every pointer to them).** The overflow map points at the bytes in the record (a short key) or in the record's block (a long one). Records never move. The bytes are released only by `erase`, after the entry has left the table and the map, and by the teardown, after the table is destroyed.

**L3 (slots are dense).** A new slot is made only when the erased list is empty, so `slot_end` is the most keys the index has held at once. *Check:* `tests/hash_map_tests.cpp`, after every call.

## 7. What has been run

On the M4, 2026-12-01, Release and sanitized, all passing:

| Test | What it establishes |
|---|---|
| `stxlib_linear_table_0` to `_11` | T3, T5 and T6 after every step of every sequence of five operations on two-place cells (integer keys with chosen hashes; text keys with three keys on one whole hash), a crowded start, a 3,000-key flood of one cell, a random run; refused storage (A1, A4, and a refused segment in 3.4) |
| `stxlib_hash_map_tests` | L1 to L3 through the public calls; the typed maps' values constructed once, destroyed once, never moved |
| `stxlib_index_refusal_tests` | section 6's "what a refusal leaves", for the hash indexes and the ordered ones: 12,000 steps each, integer and text keys |

Also: a Python model of the table (`linear_table_model.py`, with the design note) passed the integer enumeration and checks T4 directly.

## 8. Limits and what is not established

- **Not shrinking.** Cells never merge. A table that held a million keys keeps its cells when it holds ten. `clear` gives everything back.
- **One refusal is untested:** the facade's first allocation, of the index object itself (`hash_map.cpp`, `insert`), which returns `refused` before anything exists. Every other refusal is tested through the `Blocks` parameter (`tests/stx_hash/index_refusal_test.cpp`: an index told to allow 0, 1, 2 and 3 allocations before each insertion stays the same index as one never refused, and every block comes back).
- **Distribution is measured, not proved.** At four entries a cell, 0.3% to 0.7% of random keys sat in the overflow map on the M4. Nothing bounds that share for an arbitrary key set; what is bounded is the cost when it is large.
- **Not run:** hosts other than the M4 (Linux with libstdc++, Windows, wasm32), and the clang STXC passes over these files.
