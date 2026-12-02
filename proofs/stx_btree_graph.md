# stx_btree's single-threaded map as a graph: entries, exits, leaves and cycles

The method is the allocator's (`proofs/stx_minmallocpp_graph.md`; the owner's frame of 2026-11-15: the code is the model). This file traces `stx_btree::unsync::BBTreeMap` as a graph: every way in, every way out, what is written before each way out, every call that leaves the component, and every cycle with its bound. It was read off the source at the commit that carries it and must be kept in step with it. Written on the laptop. The tests of section 8 ran on the M4 on 2026-12-01 and pass, in Release and under address and undefined-behaviour sanitizers.

Audit of 2026-12-01, at the owner's request ("audit … the stx_btree library using the approach mythos used on the allocator and prove its optimality and correctness").

## Scope

| Read line by line | Not read yet (this pass) | Out, by the owner's ruling |
|---|---|---|
| `unsync_map.hpp`, `detail/unsync_tree.hpp`, `detail/tree_algorithms.hpp`, `detail/node.hpp`, `detail/node_layout.hpp`, `detail/node_stack.hpp`, `detail/root_page.hpp`, `detail/tree_walk.hpp`, `detail/vector_count.hpp`, `inline_key.hpp`, `page_allocator.hpp` | `detail/batch.hpp` (the lanes behind `find_many` and `insert_many`), `pooled_page_allocator.hpp`, `optimal_tree.hpp`, `detail/tree_packing.hpp`, `optimal_map.hpp`, `sequence_tree.hpp` | `bbtree_map.hpp`, `detail/latched_tree.hpp`, `detail/latch.hpp` (the thread-shared map: no code uses it; 2026-12-01, Q6) |

Paths below are relative to `src/algorithms/stx_btree/`. "The tree" is `UnsyncTree`; "the algorithms" are `TreeAlgorithms`.

Three kinds of fact, each with its own check, as for the allocator:

| Kind | Example | Check |
|---|---|---|
| Shape | which exits exist; what is written before a refusal; which outside calls are reachable | this file, by reading |
| Local | an index is in range; a count cannot wrap; a stack level is below 24 | the lemmas of section 5, and the static assertions they name |
| Carried state | the node invariants; the order of keys; every key under its fences | assumed at each entry and checked at each exit by `tests/stx_btree/tree_invariants.hpp`, over the enumeration of `tests/stx_btree/unsync_map_exhaustive_test.cpp` |

The call graph has no cycle: no recursion, no virtual call, no callback. The only code outside the component that runs inside it is the key's and value's move constructor and destructor, both required not to throw (`TreeShape`'s static assertions).

## 1. The structure in one paragraph

This is a B-tree, not a B+ tree: every entry is stored once. An internal node holds no keys, only short windows of its separators and its edges. Separator i's key and value live in the *head* of the leftmost leaf under edge i + 1 (entry 0 of that leaf). A leaf holds its head, if a separator is left of it, and then its keys with their values. Every node also records a prefix length: the bytes that every key reaching it shares, which its windows skip. The root lives in the root page for the tree's life, followed by up to 64 bytes that every key in the tree shares.

## 2. Entries

| Entry | File | Changes the tree |
|---|---|---|
| `find`, `contains` | `unsync_tree.hpp` `find` | no |
| `begin`, `end`, `lower_bound`, iterator `++`, `--`, `*` | `tree_walk.hpp` | no |
| `insert`, `try_insert` | `unsync_tree.hpp` `insert`, `insert_replacing` | yes |
| `remove` | `erase` | yes |
| `pop_first`, `pop_last` | the same names | yes |
| `clear`, destruction, move assignment | `release_all` | yes |
| `find_many`, `insert_many` | `detail/batch.hpp` | not traced in this pass |

## 3. Leaves: calls that leave the component

| Call | From |
|---|---|
| `allocate_page`, `deallocate_page` of the map's allocator (by default `memory::allocate`, `memory::release` and `memset`) | `reserve_pages`, the first insertion's root page, `release_page`, `release_all` |
| `memcpy`, `memmove`, `memcmp` | node moves, column moves, the count's loads, string comparisons |
| the key's and value's move constructor and destructor | entry moves inside and between nodes, `EntryBuffer`, teardown |

Nothing else is reachable. None can unwind.

## 4. Exits

"Writes" means writes to the tree's pages and members.

### 4.1 `find`

| Exit | Condition | Writes | Result |
|---|---|---|---|
| L1 | no root | none | absent |
| L2 | the query lacks the tree's shared prefix | none | absent |
| L3 | a separator equals the query | none | that leaf head's key and value |
| L4 | the leaf holds an equal key | none | its key and value |
| L5 | otherwise | none | absent |

### 4.2 `insert` (and `try_insert`, `insert_replacing` through it)

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| I1 | a rightmost leaf is remembered, the key is above its last key, has the shared prefix, and the leaf has room | one entry appended; `entry_count` + 1 | inserted |
| I2 | no root, and the allocator gives no root page | `out_of_memory` | refused |
| I3 | the key is already present (as a separator or in a leaf) | see the note below | present; the key and value handed in are untouched |
| I4 | the leaf has room | one entry; `entry_count` + 1 | inserted |
| I5 | the leaf is full, and the allocator refuses a page the split needs | every page already taken is given back; `out_of_memory`; see the note below | refused |
| I6 | the leaf is full, and the pages were had | sub-graph `insert_splitting` (4.4) | inserted |

Every exit first clears `out_of_memory` and forgets the remembered rightmost leaf (I1 and I6 may remember it again).

**Note on I3 and I5: what a refusal may touch.** Before the descent, `insert` shortens the tree's shared prefix if the key lacks part of it (`shrink_shared_prefix_for`), moving the windows of the two border paths back to match.
- At I3 this never happens: a key that is present has the shared prefix.
- At I5 it can: the key is new, lacks part of the shared prefix, lands in a full leaf, and a page is refused. The tree then holds exactly the entries it held, every invariant holds, and a shorter shared prefix is still shared by every key. But its bytes are not what they were.

So the allocator's "a refusal touches nothing" is, here: **a refusal changes no entry and breaks no invariant; I5 may shorten the shared prefix.** The headers of `unsync_map.hpp` and `detail/unsync_tree.hpp` say "the map is unchanged", which is true of its entries and should be read that way (finding F1).

### 4.3 `erase`, `pop_first`, `pop_last`

| Exit | Condition | Writes before it | Result |
|---|---|---|---|
| E1 | no root, or the query lacks the shared prefix | none | absent |
| E2 | the key is not found | the remembered rightmost leaf forgotten (it is a cache, not state) | absent |
| E3 | found in a leaf that stays at or above its minimum, or in the root leaf | one entry moved out; `entry_count` − 1 | removed |
| E4 | otherwise | sub-graph `remove` (4.5) | removed |

Removal never allocates, so it has no refusal.

### 4.4 `insert_splitting`

Entered with every page it can use already reserved (`pages_for_split`, lemma B3). In order:
1. The leaf splits; the new entry goes into one half.
2. Going up, each full internal node splits and passes a separator on; the first node with room takes it and the climb ends. If the root itself was full, the root node moves out to a reserved page and the root page becomes a new internal root (`raise_root`).
3. Coming back down the same path, the prefixes of both halves at each level are fitted to their new fences.

It has one exit and cannot fail: no call in it can refuse.

### 4.5 `remove`

1. **Take the entry out.**
   - In a leaf: move it out.
   - A separator: its successor (key 0 of its head leaf) becomes the head, and the old head moves out.

   The second case reads key 0 of a leaf right of a separator. Lemma B2 shows that leaf holds at least 4 keys. (Upstream stops the process there on an empty leaf. The stop was unreachable and was removed on 2026-12-01: finding F2.)
2. **Fix up the path.** Going up while the child is underfull: merge it with a sibling if the two and their separator fit one node, else take one entry from the sibling. A merge may leave the parent underfull, and the walk goes on; taking one never does.
3. **Lower the root** if it is an internal node left with no separator: its only child moves into the root page.
4. **Refit prefixes** of the children whose fences changed, from the lowest changed level up.

One exit; cannot fail.

### 4.6 `release_all`

Walks the tree with an explicit stack, destroys every entry and gives back every page. No recursion. One exit.

## 5. Lemmas

Notation: B_L is a leaf's capacity in keys, B_I an internal node's capacity in separators (for u64 keys and values 55 and 49); m_L = max(B_L / 8, 4) and m_I = max(B_I / 8, 4) are the minimums (`TreeShape`). The layouts guarantee 12 ≤ B ≤ 1023 (static assertions in `TreeShape`).

**B1 (splits keep the minimum).** `SplitPlace::of` leaves each half of a split at least m entries.
- A split at either end leaves the arriving side a = min(2m, B / 2) entries and the other side B − a ≥ B / 2.
- A split in the middle leaves B / 2 or B / 2 + 1 on the left, and B − B / 2 − 1 or B − B / 2 on the right.
- For B ≥ 12: a ≥ m, and B − B / 2 − 1 ≥ m.

*Check:* by arithmetic over every B in [12, 1023] and every insertion index (`check_split_places` in the exhaustive test).

**B2 (the fill invariant).** After every operation, every leaf but a root leaf holds at least m_L keys, and every internal node but the root at least m_I separators (so at least 5 children). An internal root holds at least one separator.
- *Insertion:* only splits make nodes, and B1 covers both halves.
- *Removal:* an entry leaves a non-root leaf directly only when the leaf stays at or above m_L (exit E3). Otherwise the leaf is at m_L − 1 afterwards, and the fix-up either merges it (the merged node holds at least m_L) or gives it one entry (back to m_L). The sibling it takes from holds more than B − m, so it stays above the minimum. The same holds one level up after each merge. The walk stops only at a node that is not underfull, or at the root.
- *Root:* an internal root with no separator is lowered at once.

*Check:* `TreeInvariants` asserts all three after every step of the enumeration.

**B3 (the reserve is exact).** `pages_for_split` counts one leaf, one internal page per full internal node directly above the leaf, and one more page (of the root's kind) when every node up to the root is full. `insert_splitting` takes exactly these: one leaf page for the leaf's split, one internal page per split it performs (it splits exactly the run of full nodes above the leaf), and `raise_root` takes one when the climb passes the root. No other page is taken, and none is left over.

*Check, by two books that must agree:* a counting allocator's live pages against the pages the invariant walk finds (leaves + internal nodes, the root page counted once), after every step of the enumeration. A leak, a double release or an unused reserved page breaks the equality.

**B4 (depth is at most 23; stack levels at most 24).** By B2 an internal root has at least 2 children and every other internal node at least 5, so a tree whose leaves are d levels below the root has at least 2 · 5^(d−1) leaves. Each leaf is its own page of at least 1 KiB. d = 24 would need 2 · 5^23 KiB ≈ 2.4 · 10^19 bytes, more than a 64-bit address space holds. So d ≤ 23. Hence:
- `NodeStack` (24 levels) never overflows, though `push` and `descend` do not check;
- `PageReserve::internals` (26) is enough;
- the per-level arrays sized `node_stack_levels + 1` are enough.

With the 48-bit addresses of today's hosts the same argument gives d ≤ 16.

*Check:* by this argument. No test can build the witness.

**B5 (height for n entries).** Every leaf below the root holds at least m_L keys, so there are at most n / m_L leaves, and d ≤ 1 + log base (m_I + 1) of (n / (2 m_L)). For u64 keys and values (m_L = 6, m_I = 6) and n = 2^32 that is 11 levels of internal nodes. With full nodes it is 5.

The bound is the price of bbtree's decision D22 (a minimum of an eighth, not a half). The classic half-full rule would give 6 at 2^32. It is not optimal in height; it is chosen for fewer rebalances.

**B6 (the node search cannot miscount).** `InlineKeyCount` adds one per matching slot into lanes of the slot's own width (at least 16 bits) and sums the lanes in that width. The total is at most the capacity, at most 1023, far below 2^16 (static assertion `Capacity < 2^15`). Slots past the length hold all ones; a target of all ones counts them as equal, and `equal_range` clips both ends to the length. Every index a search returns is therefore in [0, length], whatever the windows hold.

**B7 (prefix lengths fit their fields).**
- A node's prefix is a `u16`. Every `common_prefix_length` of the provided key types caps at 65535, and a prefix shorter than the true common prefix is always valid.
- The tree's shared prefix is a `u8`. `start_shared_prefix` writes at most 64 bytes, and it only shrinks afterwards.
- A custom `InlineKeyTraits` must keep the cap. That is a contract of the trait, not something the tree checks.

**B8 (shifts are below 64).** `ByteEncoding::window` shifts by 8 × (1..7) in each of its tail cases. `Window::moved_back_to` handles a shift of 8 or more bytes separately. `IntegerPrefix::compare` handles 64 dropped bits separately. `slot_shift` is 0, 32 or 48.

## 6. Cycles and their bounds

h is the tree's height in nodes (d + 1), B the larger capacity.

| Loop | Where | Bound |
|---|---|---|
| descent | `find`, `insert`, `NodeStack::search` | h |
| count over a node's slots | `InlineKeyCount::count` | B / lanes, fixed at compile time, no exit test on data |
| tie search in a leaf | `search_candidates`, `find_by_tags` | log2 B key comparisons; the tag scan is at most B bytes |
| tie search in an internal node | `search_ties` | log2 B comparisons, each a walk of at most h nodes to the separator's head |
| walk to a separator's key | `head_leaf` | h |
| fences of a stack position | `NodeStack::fences` | h levels, each at most one `head_leaf` walk per side |
| split climb and return | `insert_splitting` | h up, h down |
| prefix refit after a split | `refit_split_halves` | h levels × 2 children; an internal child's refit reads up to B separators, each a walk of at most h |
| removal fix-up | `fix_up_the_stack` | h |
| refit after a removal | `lower_and_refit_changed_fences`, `refit_left_of_separator` | h levels × at most 2 children, as above |
| shared-prefix shrink | `move_border_back` | 2 border paths of h nodes, B windows each |
| entry moves in a node | `move_entries`, `move_columns` | B |
| teardown | `release_subtree` | every node once |
| cursor step | `advance`, `retreat` | h, amortised constant over a whole walk |

**Worst-case work per operation, from the table:**

| Operation | Nodes read, usual case | Nodes read, worst case | What makes the worst case |
|---|---|---|---|
| `find` | h | h + h² log2 B | window ties at every internal level (text keys that agree for 4 bytes past the node's prefix); integer keys tie only when separators agree in their next 2 bytes |
| `insert`, no split | h | as `find`, plus 2h for a shared-prefix shrink | |
| `insert`, split | h, plus 1 or 2 new pages | about 2 B h² | a split that climbs to the root, with every refit reading its separators |
| `remove` | h | about 2 B h² | merges up to the root, with refits |
| cursor step | 1 | h | crossing to the next leaf |

Nothing is linear in the number of entries except `clear` and destruction. The worst cases are polynomial in h, and h ≤ 12 at 2^32 entries (B5).

## 7. Findings

None is a defect in what the map returns. In order of weight:

| # | Finding | Where | Suggested action |
|---|---|---|---|
| F1 | A refused insertion can shorten the shared prefix before it is refused (exit I5). No entry changes and every invariant holds, but "the map is unchanged" was too strong | `unsync_tree.hpp` `insert`; the header comments of `unsync_map.hpp` and `unsync_tree.hpp` | **Done 2026-12-01:** both comments now say "no entry changes" and name the prefix. The code is as it was |
| F2 | The component's one process stop was unreachable (B2), and the read it guarded happens one call earlier (`refit_left_of_separator` reads `head_leaf.key(0)` first) | `node.hpp` `take_head_for_successor` | **Done 2026-12-01 (owner: "remove the unreachable stop"):** removed; a comment cites B2. The component now has no stop |
| F3 | The existing tests are random runs at fixed seeds. No boundary of the fill rule (merge against take-one, a split at each index, raising and lowering the root) is reached on purpose, and no test ties pages allocated to pages in the tree | `tests/stx_btree/unsync_map_test.cpp` | Added: `tests/stx_btree/unsync_map_exhaustive_test.cpp` (section 8) |
| F4 | `stxlib_unsync_map_tests` is registered with a 600-second limit; the owner's budget is 60 seconds a test | `CMakeLists.txt` | The integrator reports its real time; shard it if it is over |
| F5 | The worst-case cost of one insertion or removal is about 2 B h² node reads, not h (section 6). It is bounded and small in practice, and it was not written down anywhere | this file | Recorded here; the ordered-map facade's documentation states it |
| F6 | The depth bound (B4) rests on the address space, and nothing checks a stack push. The argument is sound; it is the kind of fact that should be written beside the constant | `node_layout.hpp`, `maximum_depth` | The comment there states it in one line; this file carries the full argument |

Not findings, but worth knowing:
- The height bound is 11 internal levels at 2^32 entries where a half-full rule gives 6 (B5). That is upstream's measured trade (D22).
- The map's worst-case space is one-eighth full for the same reason.

## 8. What has to be run

Run on the M4 on 2026-12-01, in the fork's own build directory: Release, and RelWithDebInfo with address and undefined-behaviour sanitizers. Both pass.

| Test | What it establishes |
|---|---|
| `stxlib_unsync_map_exhaustive_tests` (new; shards) | B1 by arithmetic over every capacity and index; B2, B3 and every `TreeInvariants` check after every step of: every single insertion and every single removal from every state of the small-leaf drain families; the three-level families at their internal boundaries; text keys over a three-symbol alphabet with embedded zero bytes, in six insertion orders. It fails if the enumeration does not reach each structural event it names (leaf split, internal split, root raised, leaf merge, leaf take-one, internal merge, internal take-one, root lowered) |
| `stxlib_unsync_map_tests` (existing) | unchanged; it passes, in under 5 seconds in Release, so its 600-second limit is only loose (F4) |

## 9. Pass 2 (2026-12-01): the batched lanes and the pooled allocator

Read line by line: `detail/batch.hpp` (`BatchCutoff`, `UnsyncBatch`; the latched lanes are out with the shared map) and `pooled_page_allocator.hpp`. Neither is reached by the ordered-map facades, which insert and look up one key at a time on `MemoryBlocks`.

**The lanes** (`get_many`, `insert_many`).
- *Entries:* `UnsyncBatch::find_many` and `find_destinations`. Both require an internal root; `get_many` and `insert_many_entries` check it, with the tree's size against `BatchCutoff`, and otherwise go one key at a time.
- *Writes:* none. A lane reads nodes and issues prefetch hints; `insert_many_entries` makes every change itself, in input order.
- *Cycles:* a group runs at most 64 lanes, one live bit each. A lane moves through at most 2h + 2 stages (route and follow per level, then the leaf and one candidate) and never goes back, so a group ends after at most 64 (2h + 2) steps.
- *Stale destinations:* a destination is a leaf with the length it had when searched, or a separator. `insert_many_entries` searches a leaf again when its length has changed. After a split it sends that leaf's later destinations, and every separator's, back to the root; after any insertion that went from the root it sends all later ones there. A leaf's page is never the root page here and never moves, so a destination's page stays a leaf of the tree. A shared-prefix shrink changes windows but not the order of a leaf's keys, so a kept index stays right.
- No finding.

**The pool.**
- `take` and `give_back` are a fixed number of steps under the pool's lock: a scan of at most 16 size classes, one list operation or one carve, and at most one new chunk (two allocations).
- Pages return to the system only when the pool ends, as its header says.
- `give_back` trusts that the page came from this pool with this size and alignment (it dereferences the class it finds). That is the allocator interface's contract, not checked.
- No finding.

## 10. Pass 3 (2026-12-01): the static map's lookup

`optimal_map.hpp` is what `FrozenMap` and `FrozenTextMap` run on every lookup. This pass traced `find`, the node search, and the part of `lay_out` and of the two emitters (`TreePacker::emit_nodes`, `ColdSubtreeLayout`'s) that `find` relies on. It did **not** trace the constructions (Knuth's program, the bottom-up join, the packing program, the relayout's cost comparison) line by line; their evidence is the existing tests (`proofs/REPORT.md`, batches 3c11 and 3c12: exhaustive for up to 8 keys, differential above).

- **S1 (a lookup ends).** `find` moves from node x to `first_child[x] + rank`. Both emitters number nodes from a queue and give a node `first_child = queue.size()` at the moment it is taken off, when the queue already holds it, so `first_child[x] > x`. The node index strictly rises; a lookup visits at most `height` nodes (`Statistics::height`, computed in `lay_out`).
- **S2 (indexes and shifts).** The node search is the count of lemma B6, so a position is in [0, length]. A node holds at most 48 keys, so the exit mask's shifts are below 64.
- **S3 (prefixes are sound).** `lay_out` gives a node the common prefix of its two fences, capped at 65535, and 0 when either fence is missing. So a query that reaches a node shares the node's prefix, whatever the query is, and comparing from the prefix is exact. (A root or border node compares whole keys.)
- **S4 (ties).** Keys whose windows equal the query's are compared in order, at most a node's worth (48). Each comparison reads a key from the entries.
- **Work per lookup:** `height` nodes, one count each, and at most 48 key comparisons a node in the worst case of ties; usually one.
- **No finding.**

**What "optimal" is established to mean for the static map:**
- Knuth's construction returns an optimum binary search tree for the weights: tested exhaustively against every tree for up to 8 keys, not proved here.
- The packing is the least weighted number of node visits *for that binary tree*: tested the same way. What the map then lays out is that packing or a count-balanced layout costing at most 2% more (`proofs/stx_btree_graph_static.md`, F4).
- The whole map is therefore not shown to be the best multiway tree for the weights, only the best packing of the best binary tree; and above 1,024 keys `FrozenMap` uses the bottom-up construction, measured within 0.4% to 1.7% of the optimum on the benchmark families, not proved.

The constructions were then read line by line: `proofs/stx_btree_graph_static.md`. That pass found one defect, now fixed (zero-weight runs made the near-optimal construction's tables quadratic; `FrozenMap::build_weighted` took 2.4 GB at 20,000 such keys and refused 32,764), and seven smaller items. `sequence_tree.hpp` (RowHeightIndex) is in `proofs/stx_btree_graph_sequence.md`.
