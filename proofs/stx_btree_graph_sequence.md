# stx_btree's sequence tree as a graph: entries, exits, leaves and cycles

The method is the allocator's (`proofs/stx_minmallocpp_graph.md`), as already applied to the single-threaded map (`proofs/stx_btree_graph.md`). This file traces `stx_btree::detail::SequenceTree`, the order-statistic B-tree behind `RowHeightIndex`: every way in, every way out, what is written before each way out, every call that leaves the component, and every cycle with its bound. It was read off the source at commit `ac4bc41` (branch `claude/hash-map`) and must be kept in step with it.

Audit of 2026-12-01. Written on the laptop. **Nothing here was run:** no compiler, no test, no tool. Every statement is from reading. A claim not checked against the code is marked "not verified".

## Scope

| Read line by line | Read in part | Skimmed (what they cover only) |
|---|---|---|
| `src/algorithms/stx_btree/sequence_tree.hpp` (all 2,430 lines), `src/algorithms/stx_btree/row_height_index.hpp`, `src/algorithms/row_height_index.cpp`, `src/algorithms/stx_btree/page_allocator.hpp` | `ORDER_STATISTIC_RESEARCH.md` sections 3.1 to 3.4, 8 and 9 (sections 1, 2, 4 to 7 not read, so the proofs it cites as "C1 to C3 in section 4" were not checked); `include/stxlib/row_height_index.hpp` lines 60 to 130; the `STXLIB_REQUIRE` and `STXLIB_MODULAR` macros (not `require.cpp`) | `tests/stx_btree/sequence_tree_exhaustive_test.cpp`, `tests/stx_btree/sequence_tree_test.cpp`; the test registration in `CMakeLists.txt` lines 1994 to 2006 |

Line numbers are those of `sequence_tree.hpp` unless a file is named. "The tree" is `SequenceTree`. C is `packed_capacity` (leaf words), m is `leaf_minimum` = max(C / 4, 1), S is `branch_slots`, a is `branch_minimum` = max(S / 4, 2), h is `height_` (the number of branch levels; a root leaf has h = 0). Production (`RowHeightConfig`, `row_height_index.hpp:75`): S = 21, C = 127, m = 31, a = 5, dense leaves of up to 254 rows; a branch is 512 bytes and a leaf 1,024.

The three kinds of fact, as for the map:

| Kind | Example | Check |
|---|---|---|
| Shape | which exits exist; what is written before a refusal | this file, by reading |
| Local | an index is in range; a count cannot wrap; a stack level is below 64 | the lemmas of section 5 and the static assertions they name |
| Carried state | invariants I1 to I6 | assumed at each entry; `check_invariants()` (lines 977 to 1056) checks them, and the tests call it after every step |

## 1. The structure in one paragraph

Rows are held as runs (count, total, state). A run gives its row i the height q + [i < s], with q = total / count and s = total mod count. A leaf holds packed 8-byte entries (count 24 bits, total 38 bits, state 2 bits), or, when every row in it is a measured single row of at most 2^32 - 1 units, 4-byte heights ("dense"). A branch holds, for each child, the prefix of row counts and the prefix of heights, and the child pointers; slots past its length hold all ones. There are no parent pointers: an edit records its path in `path_`, a cursor in its own levels. Every edit decodes one leaf into a scratch list of runs, edits the list, and re-encodes it into one to three leaves (`commit_leaf_edit`), then carries the change up the path (`propagate`). A range edit is a sequence of such commits.

## 2. Entries

| Entry | Lines | Changes the tree |
|---|---|---|
| constructor | 503 to 519 | makes the root leaf |
| destructor | 520 to 523 | releases every page |
| `constructed`, `out_of_memory`, `count`, `total`, `estimate`, `revision`, `measured_count` | 532 to 543 | no |
| `offset_of`, `row_at`, `extent_of` | 546 to 634 | no |
| `seek_row`, `seek_offset`, `seek_offset_from`, `advance` | 639 to 783 | no (they write the caller's cursor) |
| `assign` | 790 to 818 | yes |
| `set_height` | 823 to 869 | yes |
| `set_heights` (`set_heights_of`) | 880, 1212 to 1276 | yes |
| `insert` | 887 to 905 | yes |
| `erase` | 909 to 921 | yes |
| `forget`, `coarsen` | 925 to 959 | yes |
| `leaf_count`, `branch_count`, `node_count`, `run_count`, `depth`, `page_bytes` | 963 to 973 | no |
| `check_invariants` | 977 to 1056 | no |

The tree cannot be copied or moved (lines 524 to 527). The compiled facade (`row_height_index.cpp`) adds no entry of its own: each of its calls is one of the above, plus a classification of a refusal.

## 3. Leaves: calls that leave the component

| Call | From |
|---|---|
| `allocate_page`, `deallocate_page` of the tree's allocator (by default `memory::allocate` with `memset`, and `memory::release`) | `reserve_pages` (1363), `release_spares` (1425), `release_live_pages` (1443) |
| `memcpy` (16 bytes) | `PrefixCount::count_all` (308) |
| `memset` (one leaf's words) | `write_leaf` (2029) |
| `fetch_add` on the process-wide revision counter (`ProcessState::sequence_revision_source` in `stxlib_state` since W5's fix, `sequence_revision.cpp`) | `next_sequence_revision`: the constructor and every successful, changing edit |
| `requirement_failed` (process stop) | `STXLIB_REQUIRE` at four places: `RunBuffer::append` (390), `ChildBuffer::append` (418), `take_leaf` (1396), `take_branch` (1406) |

Nothing else is reachable. The allocator is a template parameter, called directly. There is no virtual call and no callback. The four stops guard bounds that section 5 argues cannot be broken (R1, R2, R3, R4); unlike the map, this component keeps its stops.

## 4. Exits

"Writes" means writes to the tree's pages and members. Three kinds of write are not content and are named once here:

- **the flag:** every edit first sets `out_of_memory_` to false;
- **scratch:** `path_`, the three run buffers and the three child buffers;
- **spares:** the two lists of reserved pages and their counts.

### 4.1 Queries

`offset_of`, `row_at`, `extent_of` have no writes. Their exits:

| Exit | Condition | Result |
|---|---|---|
| Q1 | `offset_of`, `extent_of`: row at or past the end | the total; the bottom with height 0, state estimated |
| Q2 | `row_at`: empty, or offset below 0 | row 0 |
| Q3 | `row_at`: offset at or past the total | the last row |
| Q4 | otherwise | one descent of h branches and one leaf |

`extent_of` and `leaf_row_at` each end with a fallback (lines 631 to 633, 1590) that the invariants make unreachable.

### 4.2 Cursor calls (write the cursor only)

| Exit | Condition | Cursor after |
|---|---|---|
| C1 | `seek_row`, row at or past the end | at end; row = count, top = total; its run, leaf and levels are left as they were |
| C2 | `seek_row`, otherwise | placed by one descent |
| C3 | `seek_offset`, empty or offset below 0 | as `seek_row(0)` |
| C4 | `seek_offset`, offset at or past the total | as `seek_row(count - 1)` |
| C5 | `seek_offset`, otherwise | placed by one descent |
| C6 | `seek_offset_from`, cursor stale, foreign or at end, or the target outside [0, total) | as `seek_offset` |
| C7 | `seek_offset_from`, target in the cursor's leaf | re-placed in that leaf |
| C8 | `seek_offset_from`, otherwise | climbs to the lowest level whose node holds the target, then descends |
| C9 | `advance`, cursor stale or foreign, and at end | unchanged |
| C10 | `advance`, cursor stale or foreign, not at end | `seek_row(cursor.row)` first, then as below |
| C11 | `advance`, at end | unchanged |
| C12 | `advance`, otherwise | the next row, or at end after the last |

### 4.3 `assign`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| A1 | rows × estimate past the total limit, or rows past the row limit (794) | the flag | false |
| A2 | the reservation's size does not fit `size_t`, or the allocator refuses a page (806) | the flag, then set true; spares | false |
| A3 | otherwise | every old page released; a new root leaf; the estimate; the revision; then `insert_segments` | true |

### 4.4 `set_height`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| H1 | row past the end, or height outside [0, 2^38 - 1] (826) | the flag | false |
| H2 | the row is already measured at that height (836) | the flag; scratch (`path_`, `runs_`) | false |
| H3 | the total would pass its limit (839) | the same | false |
| H4 | a page is refused (842) | the same; flag true; spares | false |
| H5 | otherwise | one leaf commit; the revision | true |

### 4.5 `set_heights`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| S1 | empty span (1215) | the flag | true |
| S2 | row past the end, or the range past the end (1218) | the flag | false |
| S3 | a height outside [0, 2^38 - 1], or the heights' sum past the total limit (1224) | the flag | false |
| S4 | the new total would pass its limit (1230) | the flag | false |
| S5 | a page is refused (1240) | flag true; spares | false |
| S6 | otherwise | one commit per pass of the loop at 1244; the revision | true |

### 4.6 `insert`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| N1 | rows = 0 | the flag | true |
| N2 | a limit (893) | the flag | false |
| N3 | a page is refused (897) | flag true; spares | false |
| N4 | otherwise | one commit per segment; the revision | true |

### 4.7 `erase`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| E1 | rows = 0, or row at or past the end | the flag | true |
| E2 | a page is refused (914) | flag true; spares | false |
| E3 | otherwise | one commit per leaf touched (section 6); the revision | true |

### 4.8 `forget`, `coarsen`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| F1 | rows = 0, or row at or past the end | the flag | true |
| F2 | `forget` only: a limit (932, 936) | the flag | false |
| F3 | a page is refused (`replace_rows`, 1827) | flag true; spares | false |
| F4 | otherwise | `erase_rows`, then `insert_segments`; the revision | true |

### 4.9 The header's claim: a refused edit leaves the tree unchanged

Checked exit by exit (A1, A2, H1 to H4, S2 to S5, N2, N3, E2, F2, F3). **No refusal exit has a write to a page of the tree, to the root, the height, the row count, the total, the tallies, the estimate or the revision before it.** Every limit is tested, and every page reserved, before the first `commit_leaf_edit`, `release_live_pages` or `insert_segments`. In `forget` and `coarsen` the erase and the insertion are two steps, but both are reserved together (1827) before the erase starts, and neither can refuse afterwards.

What a refusal does write:

1. `out_of_memory_` (every edit clears it first; a memory refusal sets it).
2. Scratch, in `set_height` only (H2, H3, H4): `descend_for_edit` and `decode_leaf` run before the tests at 836 and 839.
3. The spare lists, at a memory refusal. `reserve_pages` keeps the pages it got before the allocator refused; `refuse_for_memory` then trims the lists to 8 leaves and 32 branches (1439, 1076). So after a memory refusal the tree may hold up to 8 + 32 spare pages it did not hold before. The comment at 1297 ("the spares reserved so far go back to the allocator") is true only of the pages past those counts (finding D1). Spares are not content and `page_bytes()` does not count them.

So the claim holds for content. A cursor placed before a refused edit stays valid: the revision does not move and no live page moves.

*Check:* `check_allocation_failure` (`sequence_tree_test.cpp:377`) refuses every allocation in turn for each edit kind at 10 rows and compares count, total, every row's extent and the invariants; `check_refusals` (`:443`) does the same for the limit refusals. Both use S = 4, C = 3 (see finding T1 for what that leaves out).

### 4.10 One commit (`commit_leaf_edit`, 2109 to 2179)

Entered with the leaf's new runs in `runs_` and every page it can use reserved. In order:
1. The tallies give up the old leaf's entries and measured rows.
2. The runs are cut into pieces that fit packed entries (`expand_runs`).
3. If the leaf is not the root and holds between 1 and m - 1 pieces, a sibling's entries join them (the next sibling, or the previous one for a last child). If the join would need three leaves, the own side takes exactly m pieces and the sibling keeps the rest ("borrow").
4. The pieces are written into one to three leaves, reusing the leaf's page and the sibling's.
5. `propagate` replaces the changed slots in the parent and goes up: a branch below a children merges with a sibling (and splits again if the two do not fit one node); a branch above S children splits; a split root grows a level; a root left with one child is replaced by it.

It has no refusal and no failure exit; the only stops are the four of section 3.

## 5. Lemmas

**L1 (Lemma S: splitting a run keeps every row's height).** The research document's argument (section 8.2) was read and agrees with `RunArithmetic` (149 to 219): `prefix` is i·q + min(i, s); `take_front` gives the front that prefix and the back the rest. Every call of `take_front` in the file was checked to pass 0 < rows < count (852, 857, 1781, 1791, 1866, 1911, 1939, 1996).

*Check:* `check_lemma_s` (every run of up to 16 rows and 80 units, every split).

**L2 (the fill invariant, I4, through split, merge and borrow).**

*Leaves.* Let p be the pieces to write and c the capacity used for the chunk count (2C when every piece is dense-eligible, else C; `encode_pieces`, 2062 to 2067).
- One chunk: p ≤ c. It is at least m because a non-root leaf with fewer than m own pieces is joined with a sibling of at least m entries first (2124).
- Two even chunks: p > c, so each holds at least (c + 1) / 2 ≥ m and at most c (p ≤ 2c).
- Two chunks at an end (2071 to 2073, 2082): the right holds max(p - c, c / 4), the left the rest. When c / 4 = 0 (C = 3) the right is p - c ≥ 1 = m. Otherwise the right is at least C / 4 = m and the left at most c and at least c + 1 - c / 4.
- Three chunks: only when c = C (p ≤ 3C, lemma R1), so each holds at least (2C + 1) / 3 ≥ m and at most C.
- A chunk is written dense only when all its pieces are eligible (2025 to 2028). A chunk of a mixed list holds at most C pieces, within both capacities.
- Borrow (2155 to 2158): reached only when the own pieces are not all dense-eligible, the sibling is dense and own + sibling > 2C. The own chunk is exactly m pieces. The sibling's chunk is sibling - (m - own) > 2C - 2m ≥ m rows, all from the dense sibling, so it is written dense and holds fewer than 2C. Checked for both sides (a next sibling: own first; a previous sibling: `split = total - m`, own last).
- Same-kind joins and dense own rows with a packed sibling hold fewer than c + m pieces and fit two chunks.

*Branches.* Let k be the children after the splice (2256 to 2266).
- k ≤ S + 2: at most S - 1 kept and three new. Above S it splits in two parts of at least (S + 1) / 2 ≥ a each (`split_branches`).
- A non-root node with k < a joins a sibling of at least a children (one exists: every branch has at least two children). The join holds at most a - 1 + S ≤ 2S and is written as one node or two even ones, each at least a.
- A non-root node keeps at least one child at this point: a commit removes at most one child without replacing it (an emptied leaf), and a join replaces two by at least one.
- The root: a split root gets a new root of two children (`raise_root`); a root left with one child is replaced by it (`collapse_root`); otherwise it keeps at least two.

*Check:* static assertions S ≥ 4, S ≥ 2a, C ≥ 3, C ≥ 2m (446, 447). `check_invariants` after every step of the exhaustive enumeration and of the production schedule. **But** in every small configuration of the tests m = 1, so the leaf join and the borrow are never entered there: for leaves, the merge and borrow cases above rest on this argument and on the one fixed-seed production schedule (finding T1). Branch merges (a = 2) are entered in the small configurations.

**L3 (the branch that handles a root with no child is not reachable).** `propagate`, 2311 to 2319. By L2 the root has at least two children at entry and loses at most one, so `kids` is never empty. The tree becomes empty through the other path: a root of two leaves loses one, collapses to a leaf root, and the next commit empties that leaf at 2164. *Check:* by this argument only (finding W4).

**R1 (the scratch buffers are large enough).**
- A decoded leaf is at most 2C runs (dense) or C (packed).
- An insertion adds one run of at most C pieces and splits at most one run. Joining it with equal estimated neighbours adds no piece beyond that (each piece of a uniform run but the last holds the most rows an entry can). So a commit holds at most 3C pieces (a dense leaf plus C) or 2C + 1 (a packed leaf).
- A `set_heights` commit replaces at most C rows by C runs after a cut that adds at most one: 2C + 1.
- A join holds fewer than m own pieces and at most 2C of the sibling.
- All are below `run_capacity` = 2C + dense capacity + m + 8 (1071). Children: at most S + 2, or a - 1 + S, below `child_capacity` = 2S + 4 (1074).

*Check:* `append` stops the process rather than write past the array (390, 418). The bound itself: by this argument.

**R2 (one commit takes at most two new leaves and h + 1 new branches).**
- At most 3C pieces (R1) make at most three leaves, and the leaf's own page is reused: two new.
- At most three children for one slot make each ancestor split at most once, one new branch a level; a split root takes one more for the new root. With h levels that is h + 1.
- A join or a borrow writes one or two leaves into the leaf's and the sibling's pages, and one or two branches into the node's and the sibling's: no new page. After it the parent gets at most as many children as it lost, so no split follows.

*Check:* by this argument; `take_leaf` and `take_branch` stop the process if it is wrong (1396, 1406).

**R3 (every page is reserved before the first change, and the reserve is enough).** `reserve_commits(n, 0)` (1331) ensures 2n spare leaves and n × (H + 1) spare branches, H = `height_bound`(leaves + 2n). `height_bound` is right: a tree of height h ≥ 1 has at least 2·a^(h - 1) leaves (I4), so h never exceeds it, before or after n commits of two new leaves each. All sums and products are checked (1282 to 1295); a size that does not fit refuses the edit. Per entry:

| Entry | Reserved for | Why it is enough |
|---|---|---|
| constructor | 1 leaf | the root |
| `assign` | 1 + 2·segments leaves, segments × (H + 1) branches (804) | the root leaf, then the insertion's commits. Reserved before the old pages are released (809), so the old tree is whole at exit A2 |
| `set_height` | 1 commit | one commit |
| `insert` | `segment_bound(run)` commits | see below |
| `erase` | 1 commit | see below |
| `forget`, `coarsen` | `segment_bound(run)` + 1 commits | the erase's one, then the insertion's |
| `set_heights` | W / C + W / m + 2 commits for W heights (1239) | see below |

- *`segment_bound` (1887).* A piece that is not the run's last holds 2^24 - 1 rows, or stops where one more row would pass 2^38 - 1 units. In the second case it holds at least 2^38 - 1 - q units and at least one row of q units, so at least (2^38 - 1) / 2. Hence pieces ≤ count / (2^24 - 1) + total / ((2^38 - 1) / 2) + 1. `insert_segments` takes C pieces a segment, and a front cut off by Lemma S splits into the same pieces as it did inside the whole run, so segments = ⌈pieces / C⌉ is at most the bound. Read and agreed.
- *`erase`.* Every commit but the last removes a suffix of its leaf: no run is split in two, no piece is added, the leaf fits its page or joins a sibling in their two pages, and no branch gains a child. Only the last can add one entry. Read and agreed.
- *`set_heights`.* The comment at 1233 counts commits: at most W / C end at the cap of C rows, at most 1 + W / m end at a leaf's end, one ends the range. **Its middle step is not exact** (finding W3): it says a commit that ends at its leaf's end and is not the first covers a whole leaf. Two cases are left out. (i) A commit that follows a cap-ending one starts in the middle of a leaf and may cover one row. (ii) A first commit that leaves its leaf below m (it joined two equal estimated entries) borrows from a dense sibling, and the next commit covers only the borrowed rows. I closed both by hand: in (i) the pair covers at least C + 1 rows and 2m ≤ C + 1, so pairs cost less than the W / m term allows; in (ii) the underfull commit takes no page (R2), and after it no later commit can be underfull (a commit that covers a whole leaf writes at least m rows; one that starts mid-leaf keeps the pieces before it). So the commits that can take a page are within the bound, though the commit count can be one more. *This closing argument is mine and nothing checks it.*

*Check:* the allocation-failure test, at C = 3 only, where m = 1; the stops in `take_leaf` and `take_branch`.

**D1 (the depth is at most 61; every array indexed by depth has 64 places).** By I4 a tree of height h has at least 2·a^(h - 1) ≥ 2^h leaves; by I3 each holds at least one row; rows ≤ row limit < 2^62 (insert at 893, assign at 794; no other entry adds rows). So h ≤ 61. This is the comment at 440, and it rests on a limit the code enforces, not on the address space as the map's bound does. For the production configuration the same count gives h ≤ 25.

Arrays of `maximum_levels` = 64, and how each is indexed:

| Array | Written at | Index | Checked at the write |
|---|---|---|---|
| `Cursor::levels_` (482) | `seek_row` 658, `descend_cursor_by_offset` 1655, `advance` 778 | below `height_` (the cursor's depth is the height it was placed at) | no |
| `Path::levels` (1084) | `descend_for_edit` 1693 | below `height_` | no |
| `frames` in `check_invariants` (1002) | 1040 | at most `height_` - 1: a child is pushed only below a branch whose level is above 1, and each pushed branch's level was just checked to be one less (1034) | no |
| `frames` in `release_live_pages` (1450) | 1471 | the same, from the pages' levels, unchecked | no |

No write is checked; all rest on h ≤ 61. Nothing asserts the bound. *Check:* by this argument only. No test can build the witness.

**A1 (totals and prefixes are below 2^62; no sum wraps).**
- Every edit that can raise the total tests it first, without a wrapping sum: 794 with 1107, 839, 1224, 1230, 893, 936. Each is of the form x > limit - y with both sides in range.
- Row counts: 794, 893. Ranges are clamped before they are added (930, 954, 1218, 1805).
- So at every exit total ≤ total limit ≤ 2^62 - 1 and rows ≤ row limit ≤ 2^62 - 1 (static assertion at 448), and every branch prefix, being a partial sum, is too.
- **Between the commits of one `set_heights` the total can pass the limit** (finding D2): the first commits can add their new heights before a later commit removes its old ones. The total then stays below old total + new heights ≤ 2·(2^62 - 1) < 2^63, so no signed sum overflows; only count prefixes are searched during the edit, never height prefixes; and the total is within the limit again at the exit (S4 tested the final value). Not visible to a caller.
- The height of every row is at most 2^38 - 1: a measured row by H1 and S3, an estimated row by `usable_estimate`, an approximate row because the mean of rows of at most L is at most L and a remainder forces q < L. So `piece_rows` always finds at least one row (the fallback at 1848 is not reached) and `PackedEntry::encode` never drops a bit.

*Check:* static assertion 448; `check_invariants` tests I5 at exits; the limited configuration in both tests.

**A2 (subtractions do not go below zero).** Checked each unsigned or offset subtraction:
- `remaining - count_prefix[child - 1]` and the like in every descent (558, 588, 612, 660, 1660, 1696): the child index is the count of prefixes at most the target, so the prefix before it is at most the target.
- `PrefixCount`: `counted - (Slots - length)` (264, 279): every padding slot is counted by both tests for any target below 2^63 - 1 (B1), so counted ≥ Slots - length.
- `add_upward` (2342 to 2346): a prefix from the node's slot on includes the node's old sums.
- `child_ref` (2184): prefix differences of a non-decreasing array.
- `encode_pieces`: `pieces - capacity` is evaluated only when there are two chunks (2071 to 2073); `pieces - split` with split < pieces.
- `seek_offset_from` (711, 716): the climb leaves the node's start at most the target, or stops at the root, whose start is 0, with the target at least 0.
- The tallies (2111, 2112, 2145, 2146) subtract what they counted.

**A3 (shifts are below the width).** Shift amounts in the file: 24, 38 and 62 (`PackedEntry`, 226 to 235), 32 (dense halves, 1488, 1497), 63 (the sign test, 303 to 335). All are on 64-bit unsigned values. `encode` shifts a total of at most 2^38 - 1 by 24 (below 2^62) and a state of at most 2 by 62. `set_dense_height` shifts a value of at most 2^32 - 1 by 32. 24 + 38 + 2 = 64.

**B1 (the counting descent cannot miscount).** `count_all` (297) adds, over all S slots, one for each slot at most (or below) the target, by the top bit of a 64-bit difference.
- For a live slot s and a target t, both below 2^62: t - s has its top bit clear exactly when s ≤ t; s - t has it set exactly when s < t.
- A padding slot (all ones) is counted by both tests when t < 2^63 - 1.
- The sum is at most S, in a 64-bit lane: no wrap. The loop takes ⌊S / 2⌋ pairs and the odd slot separately (330); S = 21 and S = 5 are both odd.
- So `at_most` and `below` return the number of live prefixes at most, or below, the target.
- Targets: a row below the node's rows, or an offset in [0, node total) (A1, A2), or for an insertion a row at most the node's rows (`below`, clamped at 1687). So the child index is below the length, except the insertion's clamped case.
- Count prefixes strictly rise (every child holds a row) and height prefixes do not fall, so the count is the child holding the target; for offsets it skips children of zero height, which is `row_at`'s "least row whose end is past the offset".
- Padding is all ones because `write_branch` writes it (2201 to 2205) and every branch is written by `write_branch` after it is taken.

*Check:* the exhaustive test runs a linear and a counting configuration against one model; `check_invariants` tests the padding (1161). The equivalence itself: by this argument. The vector form (300 to 315) was read, not compiled.

**V1 (cursor validity).** A cursor is used through its pointers only when `owner_ == this`, `revision_ == revision_` of the tree and it is not at end (694, 722 to 728).
- Revisions come from one counter that starts at 1 (135); a tree takes one at construction and one at every exit that changed it (812, 866, 902, 918, 1273, 1832). A new cursor has revision 0 and no owner, so it never passes.
- Every exit that changes a page of the tree takes a new revision. Exits that change nothing (N1, E1, F1, S1 and every refusal) do not, and move no live page (4.9).
- A cursor from a destroyed tree fails the test even at a reused address, within one copy of the counter (see finding W5 for "one copy").
- **What a stale or foreign cursor does:** its readers (`row`, `top`, `height`, `state`, `at_end`) return the values it was last given and touch no page. `seek_row` and `seek_offset` overwrite it. `seek_offset_from` falls back to `seek_offset` (C6). `advance` returns if it is at end (C9), else seeks to its remembered row in this tree and steps from there (C10). No path dereferences a stale pointer.
- A valid cursor's finger seek gives `row_at`'s answer: a node whose [start, start + total) holds the target holds the least row whose end is past it.

*Check:* `check_cursors` (a stale cursor after an insert and after an erase; a foreign cursor), `check_finger` (every start row against every row boundary and one unit either side, counting and linear).

## 6. Cycles and their bounds

| Loop | Where | Bound |
|---|---|---|
| descent | 554, 582, 608, 655, 1651, 1682 | h |
| count over a branch's slots | `count_all` 306, 319 | S / 2, fixed at compile time; the linear form (268, 283) at most S |
| scan of a leaf's entries | `extent_of` 620, `leaf_sums`, `leaf_prefix`, `leaf_row_at`, `place_in_leaf_*`, `decode_leaf`, `leaf_measured_rows` | 2C rows (dense) or C entries |
| finger climb | `seek_offset_from` 703 | h |
| next leaf | `advance` 750, 765 | h up, h down |
| scratch passes | `set_height` 848, 860; `cut_rows`; `insert_run`; `normalize_runs`; `expand_runs` outer loop; `chunks_needed`; `write_leaf`; `encode_pieces` | `run_capacity`; chunks at most 3 |
| pieces of one run | `expand_runs` 1991, `segment_rows` 1860 | the run's pieces; at most C a segment, and at most 3C a commit (R1) |
| segments | `insert_segments` 1905 | ⌈pieces / C⌉, each pass takes at least one row |
| `set_heights` validation | 1222 | W |
| `set_heights` commits | 1244 | W / C + W / m + 3 (R3); each pass takes at least one row |
| `erase_rows` | 1806 | each pass takes at least one row; one pass per leaf in the range, plus the borrow case below |
| splice, branch write | `propagate` 2257 to 2287, `write_branch`, `split_branches` | 2S + 4 children, 2 parts |
| upward walk | `propagate` 2253 | h + 1 (each pass returns or goes up one level) |
| prefix update | `add_upward` 2338 | h levels × S slots |
| root growth and collapse | `raise_root` 2357, `collapse_root` 2374 | one pass each in practice (at most three children; the new root has at least a ≥ 2); bounded by h in any case |
| `height_bound` | 1311 | 64 |
| reservation | `reserve_pages` 1364, 1371 | the pages asked for |
| trim | `release_spares` | the spare pages |
| teardown | `release_live_pages` 1453 | every node once, one frame a level |
| invariant walk | `check_invariants` 1010, with `check_branch`, `check_leaf` | every node once |

**Recursion (item 9).** There is none. The call graph is a tree of plain calls: `forget`/`coarsen` → `replace_rows` → `erase_rows`, `insert_segments` → `insert_run` → `commit_leaf_edit` → `encode_pieces`, `propagate` → `split_branches`, `raise_root`, `collapse_root`, `add_upward`; `seek_offset_from` → `seek_offset` → `seek_row`; `advance` → `seek_row`. No function reaches itself. The two tree walks (teardown, invariants) use an explicit array of frames. The facade adds none.

**Worst-case work per operation.** A "commit" reads and writes at most: the leaf and one sibling; per level the node, one sibling and, for a join, nothing more; then the ancestors' prefixes. That is at most 2(h + 1) nodes read and 3(h + 1) written or made.

| Operation | Nodes read, usual case | Nodes read, worst case | Linear in rows? |
|---|---|---|---|
| `offset_of`, `row_at`, `extent_of`, `seek_row`, `seek_offset` | h + 1 | h + 1 | no |
| `seek_offset_from` | 1 | 2h + 1 | no |
| `advance` | 0 (the cursor's own run) | h + 1; a stale cursor h + 1 more | no |
| `set_height` | h + 1, one commit | (h + 1) + one commit | no |
| `set_heights`, W heights | W / (rows a leaf) commits | W / C + W / m + 3 commits, 2 descents, and a reservation of up to (H + 3) pages a counted commit (finding W2) | in W, as it must be |
| `insert`, n rows | one commit | ⌈pieces / C⌉ commits, pieces ≤ n / (2^24 - 1) + units / 2^37 + 1 | **yes, with the constant 1 / (2^24 - 1)**: one entry per 16.7 million rows (60 entries for 10^9 rows). The price of the 24-bit count |
| `erase`, a range | one commit per leaf in the range | **one commit per leaf in the range, each a descent from the root; in the borrow case up to m - 1 more commits for one dense sibling, each erasing as little as one row** | **yes: linear in the leaves the range covers** (a leaf holds m to 2C rows). Finding W1 |
| `forget`, `coarsen` | 2 descents, then an erase and an insert | as `erase` plus `insert` | **yes, as `erase`** |
| `assign` | releases every old page, then an insert | the same | yes: the old tree's nodes (it is a clear) plus the insert's term |
| destruction | every page | every page | yes (a clear) |
| `check_invariants` (and the facade's `invariant_failure`) | every node | every node | yes; for tests |

So, other than clear and destruction: `erase`, `forget` and `coarsen` are linear in the leaves of their range; `insert` and `assign` are linear in rows with a constant of 2^-24; `check_invariants` is a full walk. Nothing else is linear in the number of rows. h is at most 8 for 10^7 measured rows in the production configuration at the worst fill, and 4 with full nodes.

## 7. Does the research document's invariant set match the code?

Invariants I1 to I6 (document section 8.2) against `check_invariants` and the code that keeps them:

| Invariant | Kept by | Checked by `check_invariants` | Match |
|---|---|---|---|
| I1 one leaf depth; a branch's level is its height | `write_branch` level; `raise_root`, `collapse_root` | yes (1152, and the walk treats children of level 1 as leaves) | yes |
| I2 exact prefixes; padding all ones and no child | `write_branch`, `add_upward` | yes (1161 to 1196) | yes |
| I3 entries: count ≥ 1, total ≥ 0, estimated uniform, packed fields in range, dense only where admitted | `expand_runs`, `write_leaf` | yes (1123 to 1146); the packed-field test (1140) cannot fail on a decoded entry | yes |
| I4 fill | L2 | yes (997, 1126 to 1130, 1155 to 1158) | yes |
| I5 root sums equal count and total; limits | `refresh_totals`, A1 | yes (1043 to 1047) | yes at exits; **not between the commits of one `set_heights`** (finding D2) |
| I6 tallies equal a walk's counts | `take_*`, `give_*`, 2111 to 2162 | yes (1049) | the code also keeps and checks a **measured-row tally** (1052) and calls it I6 (541, 2401); the document's I6 does not name it |

Other mismatches between the document and the code:

| # | Document | Code |
|---|---|---|
| M1 | 8.3 lists "known prototype simplifications, each to be removed in the package form": erase visits each leaf in the range; leaf search is linear; `coarsen` and `forget` are an erase followed by an insert | all three are still so (1804 to 1818; every leaf scan of section 6; 1823 to 1835). Page reservation and allocator pages were done |
| M2 | 3.4: cursors have `next()` and `previous()` | only `advance`; there is no step back |
| M3 | 3.4: an edit through a cursor keeps the cursor valid; a structural revision moves only on a split, merge or page change, with a separate value revision | no edit takes a cursor; one revision moves at every successful, changing edit; every edit invalidates every cursor. (8.1 states the code's rule) |
| M4 | 3.2: a dense leaf may hold 2-byte offsets from a leaf base | 4-byte heights only |
| M5 | 3.3: 20 children at 512 bytes, up to 126 packed entries a leaf; leaf group totals as an option | 21 and 127 (the header is 8 bytes); no group totals. (5.1 and the facade state 21 and 127) |
| M6 | 3.1: tagged node pointers; `InlineKeyCount` reused; an end split leaves min(2·minimum, capacity / 2) | the height and each branch's level tell leaves from branches; `PrefixCount` is its own code; an end split leaves max(p - capacity, capacity / 4), as 8.2 says |
| M7 | 8.1: `erase` and `coarsen` return nothing; the allocator throws; limits use stx_auxlib's checked arithmetic | both return bool; a null page refuses; hand-written comparisons. The header's "STXlib adaptation" paragraph records the first two |
| M8 | 8.1 lists no `measured_count`, `constructed`, `out_of_memory`, `revision` | the code has them |
| M9 | 9.2 times | are the prototype's, without page reservation; 9.5 says so and asks for a re-measurement. Not verified here whether one was done |

Section 9.5's figures were checked by arithmetic: the scratch is 3 × 547 runs × 24 bytes ≈ 39 KB plus about 4 KB of child buffers and path, "about 40 KB" as it says; the spare lists are kept to 8 and 32.

## 8. Findings

### 8.1 Real defects (a wrong answer, undefined behaviour, an unbounded cost)

**None found.** I found no input for which the code as read returns a wrong value, reads or writes out of range, or loops without a bound. This is a reading, not a proof; section 8.5 lists what it rests on.

### 8.2 Weaker than claimed, or a cost worth knowing

| # | Finding | Where | A state that shows it |
|---|---|---|---|
| W1 | `erase`, `forget` and `coarsen` cost one root descent and one commit per leaf in their range, not O(log n) for the range. In the borrow case one leaf can take up to m - 1 commits that erase one row each. The cost is bounded, and the research document names it, but as a prototype simplification "to be removed in the package form" | `sequence_tree.hpp:1804-1818`, `:1823-1835`, `:2155-2158`; `ORDER_STATISTIC_RESEARCH.md:1154-1166` | Production configuration. A packed leaf A whose first 30 entries stay (one is an estimated run), followed by a dense leaf B of 254 rows; `erase` from A's 31st entry over both. Commit 1 leaves A with 30 pieces; 30 + 254 > 254, so A borrows one row. Commits 2 to 30 each erase that one row and borrow one more, until B is at 224 rows. For a plain range: `erase(0, 10^7)` on a fully measured index is 40,000 to 320,000 commits |
| W2 | `set_heights` reserves for W / C + W / m + 2 commits, each two leaves and H + 1 branches, takes them all from the allocator and gives back what it did not use. For W = 1,000 in a tree of height 7 that is 41 commits: 82 leaves and 328 branches reserved, where the edit uses about 8 leaves. Only 8 + 32 pages stay between edits, so each such call makes some 370 allocations and 370 releases. Small batches (W up to about 90 at that height) stay within the kept spares. The document states the formula (9.5); its times (9.2) were measured without it | `sequence_tree.hpp:1238-1241`, `:1331-1347`, `:1076-1077` | any `set_heights` of a few hundred rows; not run, so the time it costs is not known |
| W3 | The commit count that sizes `set_heights`' reservation is argued inexactly: a commit that ends at a leaf's end and is not the first need not cover a whole leaf (after a cap-ending commit; after a first commit that borrowed). I could close the gap by hand (lemma R3), so I have no failing input; but the bound guards a process stop (`take_leaf`, `take_branch`), nothing tests it where m > 1 except one fixed-seed schedule, and the comment should carry the full argument | `sequence_tree.hpp:1233-1239` | none constructed |
| W4 | The branch for a root that lost every child cannot be reached (lemma L3). It is dead code with a comment that describes a case that does not occur | `sequence_tree.hpp:2311-2319` | none exists, by L3 |
| W5 | The revision counter is a mutable `inline` variable in a header under `src/algorithms/`, outside `stxlib_state`. `AGENTS.md` ("Hard boundaries") allows mutable process-wide state only in the state, with two recorded exceptions, neither of which this is (it is not write-once). If STXlib is linked statically into two modules, each has its own counter, and "no two trees ever hold the same revision" (header, lines 59 to 63) holds per module only. I did not find a recorded exception; I did not search the notes repository | `sequence_tree.hpp:135-140` | two modules that each link the facade: a tree in one and a later tree at the same address in the other can hold equal revisions. Reaching a wrong answer also needs a cursor carried from the first to the second; not constructed |
| W6 | `insert`, `assign`, `forget` and `coarsen` make one entry per 2^24 - 1 rows and one commit per C entries, and reserve two leaves and H + 1 branches per commit first. The limits admit row counts for which that is very large: `assign(2^50, 64)` passes both limits and asks the allocator for about 10^6 leaves and 5 × 10^6 branches (near 3.7 GiB) before it builds a tree of 0.5 to 0.7 GiB. Bounded, and refused cleanly if the allocator stops; but the work and the reservation are linear in rows, and the header does not say so | `sequence_tree.hpp:797-808`, `:1887-1897`, `:1902-1915` | `assign(1 << 50, 64)` |

### 8.3 Gaps in the tests

| # | Finding | Where |
|---|---|---|
| T1 | Every configuration of the exhaustive test, and the configuration of the allocation-failure and refusal tests, has C = 3 or 4, so m = 1 and the condition `own > 0 && own < leaf_minimum` is never true. The leaf join and the leaf borrow (`sequence_tree.hpp:2124-2159`), and the claim that they take no page, are not entered by any of them. The exhaustive test's header says merges and borrows "all occur within the scope"; for leaves they cannot. They can be entered only at the production capacities, by the 400-step fixed-seed schedule (`check_row_height_index`), and no test asserts that they were. The map's exhaustive test fails if a named structural event is not reached; this one has no such tally | `tests/stx_btree/sequence_tree_exhaustive_test.cpp:7-9`, `:845-848`; `tests/stx_btree/sequence_tree_test.cpp:61-62`, `:377-378`, `:479` |
| T2 | Both tests are registered with a 1,200-second limit; the owner's budget is 60 seconds a test. Their real times are not known here | `CMakeLists.txt:2005` |
| T3 | Nothing tests the depth bound (D1), the scratch bounds (R1) or the `set_heights` commit bound (W3) directly; each is guarded by a stop or by nothing | `sequence_tree.hpp:442`, `:1071-1074`, `:1239` |

### 8.4 Documentation gaps

| # | Finding | Where |
|---|---|---|
| D1 | "The spares reserved so far go back to the allocator" at a memory refusal: only those past 8 leaves and 32 branches do. A refused edit can leave up to 40 more spare pages than before it | `sequence_tree.hpp:1297-1303`, `:1439` |
| D2 | "Exact unsigned integers below 2^62" and I5 hold at exits, not between the commits of one `set_heights`, where the total can pass the limit (it stays below 2^63 and is not searched). The header and the document should say "at every exit" | `sequence_tree.hpp:22-23`, `:1243-1272`; document I5 |
| D3 | A cursor at end reports the state of the last run it stood on (`state()` reads `run_`), where `extent_of` past the end reports estimated. Neither header says what `state()` is at end. `seek_row` past the end also leaves the cursor's depth and levels as they were (harmless: they are not read at end) | `sequence_tree.hpp:476`, `:642-646`; `row_height_index.cpp:102` |
| D4 | The document and code disagree in the places listed in section 7 (M1 to M9, and I6's measured tally). M1 is the one that matters: the document reads as if the package had removed the per-leaf erase | section 7 |
| D5 | The `assign` comment ("the old pages go back to the allocator first") reads as if the old tree were released before the reservation. It is released after it, which is what makes exit A2 leave the tree whole; the peak is the old tree plus the whole reserve | `sequence_tree.hpp:799-809` |
| D6 | A tree whose first page failed "may only be destroyed" (line 499 to 502). That is exact for edits and for `check_invariants`, which would read a null root; queries and seeks happen to be safe (count is 0). The facade never hands such a tree out (`row_height_index.cpp:115`) | `sequence_tree.hpp:499-519`, `:985-986` |

### 8.5 What I could not verify

- Nothing was compiled or run. Whether the tests pass, how long they take, and whether the production schedule ever enters the leaf join or the borrow are not known here.
- The vector form of the count (lines 300 to 315) and the facade's `storage_as` were read as source only. No 32-bit target was considered beyond the saturation in `segment_bound`.
- Lemmas L2 (for leaf join and borrow), L3, R1, R2, R3 (the `set_heights` count) and D1 rest on the arguments above and on no test that is known to reach them.
- `requirement_failed`, `memory::allocate` (including 64-byte alignment) and `memory::release` were not read.
- The research document's sections 1, 2 and 4 to 7 were not read; its proofs C1 to C3 are cited in section 8.2 and were not checked.
- `include/stxlib/row_height_index.hpp` was read only at lines 60 to 130.
- The second-order claim of weak B-trees (amortised constant rebalancing, Huddleston and Mehlhorn) was not checked against this code; section 6 gives worst cases only.

## 9. After this audit (2026-12-01)

Run on the M4, Release and under address and undefined-behaviour sanitizers, all passing.

**T1 is closed.** `tests/stx_btree/sequence_tree_test.cpp` now enters the leaf join and both borrows, comparing every row with a flat model and checking I1 to I6 after every step:

| Test | Configuration | What it reaches |
|---|---|---|
| `check_leaf_rebalance` | leaf minimums of 2, 3 and 4, with and without dense leaves | A mixed schedule of 500 steps, then a drain one row at a time. One row's erase cannot empty a leaf of two or more entries, so every leaf that goes away in the drain went through the join; the test fails below 20 of them |
| `check_leaf_borrow_scan` | leaf minimums of 2 and 4 | A two-row approximate run at every place of a measured tree, then its neighbours erased one at a time. Takes the borrow from the leaf after |
| `check_leaf_borrow_from_before` | leaf minimum 4, eight branch slots | A dense leaf filled from its left to 31 rows, then the parent's last leaf cut below the minimum. Takes the borrow from the leaf before |

The borrows cannot be seen from outside the tree, so they were counted once with a print in `commit_leaf_edit` (not kept): 20 from the leaf after, 6 from the leaf before, about 19,000 joins. With a leaf minimum of two no borrow was reached: it needs a dense sibling of exactly twice the packed capacity.

**T2 is closed.** Both sequence tests take about a second on the M4 (four under sanitizers); their limit is now 60 seconds.

**D1 and D5:** the two comments now say what the code does.

**Left as written, for the owner:** W1 and M1 (erase, forget and coarsen cost one commit a leaf: bounded, and the research document names it as a simplification to remove); W2 (a `set_heights` of a few hundred rows reserves far more pages than it uses); W5 (the revision counter is process-wide mutable state outside `stxlib_state`, which the hard boundaries do not list as an exception); W6 (`assign` and `insert` are linear in rows / 2^24); T3; D2, D3, D4, D6.
