# stx_btree's static map: the constructions, as a graph

The method is the allocator's (`proofs/stx_minmallocpp_graph.md`) as used for the single-threaded map (`proofs/stx_btree_graph.md`). Section 10 of that file traced the static map's `find` and named what it did not trace: the constructions. This file traces them: every way in, every way out, what is written before each way out, every call that leaves the component, every loop with its bound, and the lemmas the bounds rest on. It was read off the source at commit `ac4bc41` (branch `claude/hash-map`) and must be kept in step with it. Written on the laptop on 2026-12-01.

**Nothing here was run.** No C++ was compiled, built or executed. Three small Python scripts were run; section 9 says what they are and what they are not.

## Scope

| Read line by line | Skimmed for coverage only | Not read |
|---|---|---|
| `search_weights.hpp`; `optimal_tree.hpp`; `detail/tree_packing.hpp`; `detail/array.hpp`; `optimal_map.hpp` (all of it; the lookup half is section 10 of the sibling file); `src/algorithms/frozen_map.cpp`; `include/stxlib/frozen_map.hpp` lines 1 to 123 | `tests/stx_btree/optimal_tree_test.cpp`, `tests/stx_btree/optimal_map_test.cpp`, `tests/frozen_map_tests.cpp`; `proofs/REPORT.md` batches 3c11, 3c12 and the pointer-width table | `inline_key.hpp` and `text_view_key.hpp` beyond the signatures of the four trait functions the build calls; `stxlib/vector.hpp`, `stxlib/result.hpp` beyond `success`; `memory::allocate` and `memory::release`; `docs/OPTIMAL_TREES.md` (cited by `optimal_tree.hpp:21`; not in this worktree) |

Paths below are relative to `src/algorithms/stx_btree/` unless they start with `src/`, `include/` or `tests/`. n is the number of keys. W is the total mass: the sum of all key and gap weights. cap is the node capacity in keys (48, 24 or 12 in `OptimalMap`; at most 63 in the packer).

Three kinds of fact, as in the sibling files:

| Kind | Example | Check |
|---|---|---|
| Shape | which exits exist; nothing is moved before the last failure | this file, by reading |
| Local | an index is in range; a cost fits its type; a recursion is at most 31 deep | the lemmas of section 4 |
| Result | the tree is optimal; the packing is least | the lemmas where they are arguments; otherwise the tests, over the domains section 6 states |

The call graph has one cycle: `bottom_up_build` calls itself (lemma S4). Everything else is loops, most over explicit stacks held in `detail::Array`. There is no virtual call and no callback.

## 1. The pipeline in one paragraph

`FrozenMap::build` and `build_weighted` (`src/algorithms/frozen_map.cpp`) check the input, copy the keys and values into the facade's own vectors, make scratch copies of the keys and of the positions 0..n-1, and call `OptimalMap::build` on the scratch. That builds a binary search tree over key indexes (`OptimalTreeBuilder`: `balanced` for the unweighted build, `knuth` for weighted builds of up to 1,024 keys, `bottom_up` above), packs it into nodes (`TreePacker::pack`), re-lays cold subtrees by count (`ColdSubtreeLayout::relayout`, slack 2%), and writes the nodes and moves the entries in (`lay_out`).

## 2. Entries and exits

"Writes" means writes to the caller's keys and values, or to the result. Working storage is local to each call and is released on every exit by the destructors of `detail::Array` and `Scratch`.

### 2.1 `OptimalTreeBuilder::knuth` (`optimal_tree.hpp:125`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| K1 | n above 2^31 - 2, or not exactly n + 1 gap weights | 126 | invalid_argument; nothing allocated |
| K2 | (n + 1)(n + 2) / 2 above 2^28 cells (n at least 23,169), or the product not representable | 131, 349 | limit_exceeded; nothing allocated |
| K3 | the prefix sums, the triangle, the row offsets or the root array cannot be had | 352 | out_of_memory |
| K4 | the parent array, the stack or the shape cannot be had | 394, 414, 421 | out_of_memory |
| K5 | otherwise | 424 | the tree and its cost |
| stop | no root reproduces an interval's cost | 410 | process stop; unreachable by lemma S3 |

### 2.2 `balanced` (`optimal_tree.hpp:147`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| A1 | as K1 | 148 | invalid_argument |
| A2 | storage (parents, stack, shape, the cost walk's stack) | 155, 167, 275, 279 | out_of_memory |
| A3 | otherwise | 283 | the tree and its cost |

### 2.3 `bottom_up` (`optimal_tree.hpp:184`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| U1 | as K1 | 185 | invalid_argument |
| U2 | n = 0 | 191 | the empty tree |
| U3 | storage (the four per-key arrays; a join's chain, tables or stack; the cost walk) | 195, 513 to 551, 578, 211 | out_of_memory |
| U4 | some join's chain has s keys with (s + 1)^2 above 2^28, that is s at least 16,384 | 547 | limit_exceeded. This is not "before allocating" for the construction as a whole: the per-key arrays and every earlier join's tables have been allocated and worked. It is before that join's table |
| U5 | otherwise | 215 | the tree and its cost |

U4 depends on the weights, not only on n (finding F1).

### 2.4 `TreePacker::pack` (`tree_packing.hpp:88`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| stop | capacity outside 1..63 | 90 | process stop (a caller's defect) |
| P1 | n = 0 | 92 | true; `packed` empty (no node, `key_begin` empty) |
| P2 | storage | 98, 128, 139, 183 | false; `packed` unusable |
| P3 | otherwise | 183 | true |
| stop | a width has no split; a node's exits are not its keys + 1 | 172, 327 | unreachable by lemma S5 |

Precondition, not checked: `shape` is a search tree over exactly n keys. The three builders give one.

### 2.5 `ColdSubtreeLayout::relayout` (`tree_packing.hpp:357`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| stop | capacity outside 1..63 | 360 | process stop |
| R1 | n = 0 | 362 | true; `laid` empty |
| R2 | storage | 366, 381, 417, 429 to 475 | false; `laid` unusable |
| R3 | otherwise | 479 | true |
| stop | a non-empty child interval of a kept packed node has no packed child | 468 | unreachable: the keys between two neighbours in a packed node are exactly the keys of the node under that exit |

### 2.6 `OptimalMap::build` (`optimal_map.hpp:257`) and `lay_out` (`:518`)

| Exit | Condition | Line | Moved out of the caller's keys and values |
|---|---|---|---|
| B1 | malformed weights | 260 | nothing |
| B2 | keys, values and key weights differ in length | 264 | nothing |
| B3 | more than 2^32 - 1 keys | 270 | nothing (dead: B1 already refuses above 2^31 - 2) |
| B4 | keys not strictly ascending | 277 | nothing; the keys are compared through `const` references |
| B5 | the tree construction fails, with its own kind: invalid_argument, limit_exceeded (K2, U4) or out_of_memory | 286 | nothing |
| B6 | `pack` or `relayout` returns false | 293 | nothing |
| B7 | `lay_out` returns false: the nodes, the entry block, the fences or the depths cannot be had | 522 to 525 | nothing |
| B8 | otherwise | 305 | every key and value, each once |

**A failed build leaves the caller's keys and values untouched: verified.** The only statement that moves from them is `optimal_map.hpp:575`. It comes after `lay_out`'s four allocations (lines 522 and 523), which are that function's only failure points and the build's last. Between them and line 575 the keys are only read (`common_prefix_length`, `query_of`, `window`, all taking `const` references: `inline_key.hpp:303` to `:510`, `text_view_key.hpp:39` to `:68`, signatures only). `OperationResult::success` stores the map by value and allocates nothing. The move loop runs `packed.keys.size()` times into room for n; the two are equal because every key is emitted once (lemma S6). The header's comment (`optimal_map.hpp:252`, `:515`) is true as written.

The header at `optimal_map.hpp:253` to `:256` lists invalid_argument and out_of_memory only. B5 can also be limit_exceeded.

### 2.7 `FrozenMap::build`, `build_weighted` and the text forms (`src/algorithms/frozen_map.cpp:203`, `:336`)

| Exit | Condition | Line | Result |
|---|---|---|---|
| M1 | keys and values differ in length | 93 | invalid_argument |
| M2 | more than `key_limit` (2^31 - 2) keys | 97 | limit_exceeded |
| M3 | weighted, and not n key weights and n + 1 gap weights | 101 | invalid_argument |
| M4 | keys not strictly ascending | 212, 345 | invalid_argument, code = the first index out of order (saturated to 32 bits) |
| M5 | text only: the total key length is not representable | 350 | limit_exceeded |
| M6 | the facade's copies or scratch cannot be had | 217 to 225, 150, 356 to 377 | out_of_memory |
| M7 | `OptimalMap::build` fails | 153 | its error, unchanged: out_of_memory, or limit_exceeded from U4 with the operation `stxlib.stx_btree.optimal_tree` |
| M8 | the map's own block cannot be had | 155 | out_of_memory; the built map is destroyed |
| M9 | otherwise (n = 0 builds no template map) | 235, 391 | the map |

The facade's inputs are `View`s and are only read, on every exit. What `OptimalMap::build` moves from is the facade's scratch (line 224, line 149). The result object is filled only after the last failure point (lines 231 to 235).

Limits the facade applies: `key_limit` = 2^31 - 2, tied to `maximum_search_keys` by a static assertion (line 31); `knuth_limit` = 1,024. It applies no limit on the weights: any 64-bit values, zero included, are admitted.

M7's limit_exceeded is not in the facade's contract (`include/stxlib/frozen_map.hpp:33` to `:37`, `:85` to `:87`): finding F1.

## 3. Calls that leave the component

| Call | From |
|---|---|
| `memory::allocate`, `memory::release` | `detail::Array` (`array.hpp:97`, `:107`, the destructor), `OwnedEntries` (`optimal_map.hpp:156`, `:192`), the facade's `Scratch` and `place_map` |
| `memcpy`, `memmove` | `Array::reserve`, `append`, `copy_of` (`insert` and `erase` exist and are not called by this code) |
| the key's and value's move constructor and destructor (not throwing, by static assertion) | `lay_out` line 575; `OwnedEntries::clear` |
| the key traits: `compare_from`, `query_of`, `window`, `common_prefix_length` | `build` line 278; `lay_out` lines 535 to 553 |
| `Vector<u64>::copy_of`, `Vector::with_capacity`, `push_copy`, `append_copies`; `compare_text` | the facade |
| `detail::requirement_failed` (the process stop) | the `STXLIB_REQUIRE` sites of section 2 |

The compiler's own 128-bit multiply and divide helpers may be called for `ExactCost` arithmetic (`narrow_costs_fit`'s division, the relayout's two multiplications). Not checked on compiled objects. Nothing else is reachable. None can unwind.

## 4. Lemmas

**S1 (Knuth's indexes are in range).** `RowTriangle` puts cell (i, j), 0 <= i <= j <= n, at `offset[i] + j`, with `offset[0] = 0` and `offset[i + 1] = offset[i] + (n - i)` (`optimal_tree.hpp:294` to `:302`).
- Row i then occupies `offset[i] + i` to `offset[i] + n`, and row i + 1 starts at `offset[i] + n + 1`. Row 0 starts at 0. The last cell is `offset[n] + n` = n (n + 1) / 2 + n = (n + 1)(n + 2) / 2 - 1. So the cells map one to one onto [0, cell count).
- The root array has n + 1 entries. For length L the loop reads `roots[first]` and `roots[first + 1]` with first <= n - L, so indexes at most n - L + 1 <= n. Both were written at length L - 1, whose `first` ran to n - L + 1. `roots[first + 1]` is still the previous length's value, because this length writes it only at the next step (line 377).
- By induction every stored root of (i, j) lies in [i, j - 1]. For L = 1 it is i. For L > 1, `low` = root(i, j - 1) is in [i, j - 2] and `high` = root(i + 1, j) is in [i + 1, j - 1]; the chosen root is in [low, high], or is `low` if the window were empty. Either way it is in [i, j - 1]. This holds whether or not the window is right, so it does not lean on S3.
- Hence every read is of a cell (i, r) with i <= r, or (r + 1, j) with r + 1 <= j (lines 366, 370, 408). Each is of a shorter length, already written, or of length 0, zero from `assign`.
- In `recovered_tree` the probe at line 408 runs with `chosen` <= end - 1; line 410 stops the process before `chosen` reaches `end`.

The same argument covers `bottom_up_join`'s square table (lines 553 to 577): indexes `a * side + b` with 0 <= a <= b <= count and side = count + 1, so at most side^2 - 1; rows `low + 1`, `candidate + 1` and `a + 1` are at most b <= count.

*Check:* this argument. The tests would see a wrong index only under the address sanitizer.

**S2 (no cost, sum or size wraps).**
- *Sizes.* `knuth` validates first (n <= 2^31 - 2), then `triangle_cells` forms n + 1, n + 2 and their product with checked builtins (lines 246 to 248) and refuses above 2^28. With 64-bit sizes the product is below 2^62. With 32-bit sizes it wraps from n = 65,535, is caught, and every such n is above the limit anyway (the limit bites at n = 23,169: 268,436,035 cells against 268,435,456). `square_cells` checks its product the same way (line 264). `Array::reserve` checks the element count against the largest byte count before multiplying (`array.hpp:85`) and never doubles past it (`:91`). Offsets are built by addition and are at most the cell count.
- *64-bit costs.* `narrow_costs_fit` (line 311) admits 64-bit costs when W (b + 2) <= 2^63 - 1, b the bit length of n, which equals ceil(log2(n + 1)). The largest value formed is `best + cost_mass` at line 376. By induction on the length: each cell of a shorter interval is the true optimum of that interval, which is at most its mass times b (the balanced tree over it costs no more: no key or gap is charged more than b levels). So any candidate sum C(i, r) + C(r + 1, j) is at most (W(i, r) + W(r + 1, j)) b <= W b, and with the mass added at most W (b + 1). That is inside the check, with one W to spare. Prefix sums and masses are at most W. The check covers the largest intermediate value.
- *128-bit costs.* No check runs, and none is needed: W < 2^96 for any admitted input, and Knuth's largest value is below 2^84 at its largest n (23,168). For `bottom_up`, `BinaryTreeRules::cost` and the packer, every value is at most the cost of some tree or packing, at most W times the deepest level, at most W n < 2^127 for n <= 2^31 - 2 (Python: log2 = 126.99999999). The header's sentence that the constructions "check that their largest intermediate value fits before they start" (`search_weights.hpp:16`) describes the 64-bit path only; the 128-bit path is safe by the type's range.
- *The relayout's products* (`tree_packing.hpp:433`, `:434`): `packed_visits * (100 + slack)` and `count_visits * 100`. With the facade's slack of 2 these cannot wrap for n <= 212,632,565 whatever the weights (Python). Above that, wrapping would need weights near 2^64 and a packing whose cost is near W n. Not shown reachable, not shown impossible: see section 8. The parameter is 64-bit and `100 + slack_percent` itself wraps for a direct caller passing more than 2^64 - 101; `OptimalMap` passes a 32-bit value.
- *The packer's table offsets* (`tree_packing.hpp:133`): the sum of widths is at most cap n. With 64-bit sizes that is below 2^37. With 32-bit sizes it would wrap from n = 89,478,486 at capacity 48 (68,174,085 at 63), unchecked, and the tables would then be too small. The packer's own arrays need at least 52 n bytes by then (4.6 GB at capacity 48), more than a 32-bit address space, so `OptimalMap` cannot reach it. At capacity 63, which only a direct caller can pass, the same count needs 3.5 GB plus the caller's tree: not excluded by address space alone. Finding F8.
- *Narrow fields.* A subtree size is a `u32`, at most n. `left_share` and `best_width` are `u8`, at most 62 and 63. `first_child` and `key_begin` are `u32`, at most the node and key counts, both at most n. A node's `length` is a `u16`, at most 48. Exit-mask shifts are at most 63.

*Check:* this argument, the static assertions of `optimal_tree_test.cpp:38` to `:58` and `optimal_map_test.cpp:60` to `:64`, and `check_edges`'s two 128-bit instances (64 and 40 keys).

**S3 (the window is Knuth's, and the root is the leftmost optimum).** Write c_r(i, j) = C(i, r) + C(r + 1, j) for root r of interval (i, j).
- The mass is W(i, j) = prefix[j] - prefix[i] + q_i: a term in j plus a term in i. So the quadrangle inequality holds for W with equality, and W is monotone on nested intervals because weights are unsigned.
- Yao's theorem then gives the quadrangle inequality for C: C(i, j) + C(i', j') <= C(i', j) + C(i, j') for i <= i' <= j <= j'. Taken as published; not re-proved here.
- *Left bound.* For r < r' <= j - 2, the inequality at r + 1 <= r' + 1 <= j - 1 <= j gives c_r(i, j - 1) + c_r'(i, j) <= c_r'(i, j - 1) + c_r(i, j). Let r' be the leftmost optimum of (i, j - 1). Then c_r'(i, j - 1) < c_r(i, j - 1) strictly for every r < r', so c_r'(i, j) < c_r(i, j): no root left of r' is optimal for (i, j).
- *Right bound.* For r <= r', the inequality at i <= i + 1 <= r <= r' gives c_r(i, j) + c_r'(i + 1, j) <= c_r(i + 1, j) + c_r'(i, j). Let r be the leftmost optimum of (i + 1, j). Then c_r(i + 1, j) <= c_r'(i + 1, j) for every r' > r, so c_r(i, j) <= c_r'(i, j): r is at least as good as anything to its right.
- So the leftmost optimum of (i, j) lies in [leftmost optimum of (i, j - 1), leftmost optimum of (i + 1, j)]. The code's window is exactly that (lines 363, 364: `roots[first]` and `roots[first + 1]` of the previous length, see S1). The scan goes left to right and replaces only on strictly less (line 371), so it keeps the leftmost minimum of the window, which is the leftmost optimum. By induction every stored root is one, and every cell is the exact optimum.
- `recovered_tree` takes the least r whose two cells sum to C(i, j) - W(i, j) (line 408). In exact integers that is the leftmost optimum again, without the root array. One exists, so the stop at line 410 is unreachable.
- The cost model matches the recurrence: a root adds one comparison to every key and every gap of its interval, which is W(i, j); a bare gap costs 0 (`search_weights.hpp:10` to `:14`).

The header's statement "returns the leftmost optimal root of every interval" (`optimal_tree.hpp:23`) holds. `bottom_up_join`'s chain program is the same recurrence with the chain's masses (`chain_mass`, again a term in a plus a term in b), so the same argument covers its window (lines 558 to 563).

*Check:* this argument. The tests check the cost against two references but never the choice among ties. A consequence of the tie rule is finding F1.

**S4 (the recursion in `bottom_up_build` is bounded).**
- *By what.* A call on s >= 2 keys recurses on floor(s / 2) and on s - floor(s / 2) - 1 keys (line 487). A call on 0 or 1 keys returns at once (lines 476, 480). So the depth is at most floor(log2 n) + 1: 31 for the largest admitted n. The weights play no part.
- *Enforced where.* `SearchWeightRules::validate` refuses n above 2^31 - 2 at `bottom_up`'s first line (185), before the traversal; `bottom_up_build` is private and has no other caller. The static assertion at line 454 ties `maximum_bottom_up_depth` (32) to that limit. There is no depth counter at run time and none is needed.
- *Stack per level.* The source states 256 bytes (line 473), so about 8 KiB in all. A frame holds five parameters and at most six scalars; `bottom_up_join` (eight parameters, about twenty locals, some 128-bit) has one call site and may be inlined into it. The figure was not measured here: not verified. The comment's "six arguments and two locals" (line 471) does not match the signature (five parameters).
- Everything else that follows the tree's shape is iterative on heap stacks: `balanced` and `recovered_tree` (`pending`), `chain_link` (`chain_visits`; the chain's depth is decided by the weights, as its comment says), `post_order`, `emit_nodes` (`walk`), `count_layout_visits`, `BinaryTreeRules::cost`.

*Check:* this argument; `tools/check_stxc_smells.py` reads the `recursion-bound:` line (not run here).

**S5 (the packing recurrence is least, and its tables are indexed in range).** A packing cuts the tree into connected pieces of at most cap keys; its cost is the sum, over pieces, of the mass under the piece's top key.
- *Recurrence.* Fix key v and the number k of keys of v's subtree in v's piece. The piece splits into v, a keys in the left subtree and b in the right, a + b = k - 1. If a = 0 the left child, if any, tops its own piece and the best it can do is `best_alone`. If a >= 1 the left child is in v's piece with a connected piece of a keys of its own subtree, and what that costs below it is F(left, a) without the visit F counted at the child: F(left, a) - W(left). The two sides do not interact. So F(v, k) = W(v) + min over a + b = k - 1 of G(left, a) + G(right, b), and the best packing of the tree costs min over k of F(root, k). That is lines 152 to 182 with `share_cost` (line 194). Every k from 1 to min(cap, size) is tried, and every a.
- *A split always exists* (the stop at line 172): k - 1 <= min(cap - 1, size(left) + size(right)); take a = min(k - 1, width(left)); the rest fits the right width.
- *Indexes.* Key v's cells are `table_begin[v]` to `table_begin[v + 1] - 1`, one per k in 1..width(v). `share_cost` is called with `keys` at most the child's width (line 158's bound; line 160's skip), and with 0 for an absent child, whose width is 0. `emit_nodes` reads `left_share` at (key, keys) where `keys` is a `best_width` or a share, each within its key's width and positive only for a present child.
- *Emission.* Children come before parents in `post_order` (a reversed root-right-left walk). `emit_nodes` walks each piece in order, emits its keys ascending, numbers exits left to right, and queues child pieces in exit order; `first_child` is the queue's length when the node is taken off, so children are consecutive and after their parent (lemma S1 of the sibling file's section 10). A piece of k keys has k + 1 exits, at most 64, so the mask shift is at most 63.
- *Ties.* Among equal costs the least k and the least a win (strict `<` at lines 166, 176). A child whose subtree has mass zero is therefore never taken into its parent's node, and a zero-mass subtree packs as one key per node.

*Check:* this argument; `check_packing` compares the cost with every edge cut for trees of up to 12 keys at capacities 1 to 4.

**S6 (`relayout` keeps the capacity, and reports the cost of what it lays out).**
- *Capacity.* A node is either a packed node's keys unchanged (at most cap, by `pack`) or `count_separators` of its interval. That gives all c keys when c <= cap. Otherwise it takes m = floor(c / (t + 1)) separators, where t = `child_capacity_for(c, cap)` is the largest (cap + 1)^j - 1 below c. Since c <= (cap + 1)^(j + 1) - 1, m <= cap; since c > t, m >= 1. (If the growth stopped at the type's limit instead, (t + 1)(cap + 1) is above the type's largest value, so above c, and m <= cap again.)
- *Children shrink.* c < (m + 1)(t + 1), so the c - m keys left over fill m + 1 children with at most t each: one level less. The count layout of c keys has the fewest levels cap allows. Separators are strictly ascending and inside the interval.
- *Each key once.* The root interval is all keys. A node's children are the intervals between its keys; empty ones are skipped (line 465). So the nodes' keys partition the keys, and `laid.keys` holds n entries. This is what `lay_out`'s move loop relies on.
- *Cost.* `laid.cost` adds the mass of each node's interval (line 425): every search for a key or gap of the interval visits that node, and no other search does. `count_layout_visits` adds the same masses over the same intervals, from the same `count_separators`, so the figure compared at line 434 is the cost of the subtree the loop then lays out.
- *Against the packing.* A subtree goes by count only when its count cost is at most (100 + slack) / 100 of the packing's there; such subtrees are disjoint (below one, everything is by count); elsewhere a node's interval mass is the packed node's. So the result costs at most (100 + slack) / 100 of the packing, and with slack 0 never more than the packing, as `tree_packing.hpp:351` says.
- A packed subtree of mass zero always goes by count (0 <= 0), so the one-key nodes of S5's tie rule do not survive into the map.

*Check:* this argument; `check_packing`'s `walked_cost` (reported cost against a walk of the nodes) and node-size checks, for up to 12 keys exhaustively over cuts and for six trees of 2,000 to 5,000 keys.

**S7 (the balanced tree is optimal for constant weights).** With every key weight p and every gap weight q, a tree with internal path length I costs (p + q) I + n p + 2 n q (keys cost p (I + n), gaps q (I + 2n)). `balanced` splits n + 1 gaps into halves that differ by at most one at every level, so all gaps lie on two adjacent levels, which is the least I. `optimal_tree.hpp:142` to `:146` holds. For other weights it is only balanced.

*Check:* this argument; the tests compare it with Knuth on constant weights.

**S8 (a join is exact in its own problem).** `bottom_up_join` collects the left tree's right spine, the middle key and the right tree's left spine in ascending order, with the subtrees hanging between them as atoms (lines 509 to 539; atom t lies between chain keys t - 1 and t). Any tree over the chain keys that keeps the atoms whole costs the sum over chain keys of the mass under each, plus the atoms' own costs, which do not depend on the tree. The chain program minimises the first sum exactly (S3). So the join is the best tree among those that keep every atom whole. It says nothing about trees that break an atom, which is why the construction is not exact.

`subtree_cost` (lines 442, 483, 638) is written and read only by itself; the returned cost comes from `BinaryTreeRules::cost` (line 210). Finding F7.

## 5. Loops, bounds and costs

| Loop | Where | Bound |
|---|---|---|
| mass, prefix sums | `total_mass`, `cost_prefix`, `mass_prefix`, relayout line 370 | 2n + 1; n |
| bit length | `narrow_costs_fit` | 32 (64 by type) |
| zero fill, offsets | `RowTriangle::prepare` | (n + 1)(n + 2) / 2; n |
| lengths x starts | `knuth_by_diagonals` | n (n + 1) / 2 intervals |
| candidates in a window | line 369 | per length L: the windows overlap only at their ends, so their sizes sum to at most (n - L + 1) + (n - 1). Over all lengths: at most 1.5 n^2 - 1.5 n + 1 |
| root recovery | `recovered_tree` lines 398, 408 | 2n + 1 pops; probes sum to at most n (n + 1) / 2 (a tree that is a left path) |
| halving stack | `balanced` | 2n + 1 pops |
| cost walk | `BinaryTreeRules::cost` | n |
| recursion | `bottom_up_build` | depth 31; 2n + 1 calls |
| spine walks | `bottom_up_join` lines 511, 523, 533 | the chain length s |
| chain program | lines 554 to 577 | (s + 1)^2 cells zero-filled in each of two tables; at most 1.5 s^2 candidates; `chain_mass` once per interval |
| chain linking | `chain_link` | 2s + 1 intervals, three stack entries each at most |
| post-order, sizes | `post_order`, `pack` line 104 | n |
| packing program | `pack` lines 144 to 181 | per key at most cap (cap + 1) / 2 inner steps (1,176 at cap 48). The header's formula (`tree_packing.hpp:23`) leaves out the steps line 160 skips; its bound n cap^2 holds |
| emission | `emit_nodes` | n keys, 2n walk steps |
| packed intervals and visits | relayout lines 387, 402 | packed nodes x (cap + 1) |
| relayout queue | line 422 | laid nodes x (cap + 1) |
| count cost of a kept node | `count_layout_visits` | about (keys in its interval) / cap + 1 steps; run once per packed node that is reached and kept |
| separators | `count_separators`, `child_capacity_for` | cap; at most 9 products at cap 12 for counts below 2^31 |
| nodes, slots, entries | `lay_out` | nodes x (48 slots + cap + 1 exits); n moves |
| array growth | `Array::reserve` | at most 64 doublings; one copy of the old contents |

**Cost of each construction** (h_p is the packing's height in nodes):

| Construction | Time | Working storage |
|---|---|---|
| `knuth` | n^2 / 2 intervals, at most 1.5 n^2 candidates, at most n^2 / 2 recovery probes | (n + 1)(n + 2) / 2 cells of 8 or 16 bytes, plus 4 arrays of n |
| `balanced` | n | 3 arrays of n and a stack |
| `bottom_up` | n log n when spines are short; the sum over joins of (s + 1)^2 otherwise. With all weights zero the top chain is floor(n / 2) + 2 keys and the cells sum to about n^2 / 2 (section 9) | 5 arrays of n; the largest join's (s + 1)^2 cells at 16 + 8 bytes, kept to the end |
| `pack` | at most n cap (cap + 1) / 2; much less for balanced trees | at most cap n cells of 17 bytes, plus 6 arrays of n |
| `relayout` | n, plus (the sum of kept packed nodes' interval sizes) / cap: at most about n h_p / cap | 4 arrays of n, 3 of packed nodes, the queue |
| `lay_out` | n, plus 48 slots a node | 128 bytes a node and one entry a key (both kept); 2 arrays of nodes |

`Array::assign` rounds its block up to a power of two of at least 16 elements (`array.hpp:89` to `:96`), so each figure above can be nearly doubled in memory actually taken. The map's node array keeps that slack for its life (finding F6).

**At `FrozenMap`'s Knuth limit, n = 1,024 (worst case):**

| | Count |
|---|---|
| triangle cells | 525,825 |
| intervals | 524,800 |
| candidate evaluations (two loads, an add, a compare) | at most 1,571,329 |
| recovery probes | at most 524,800 |
| packing inner steps at cap 48 | at most 1,204,224 |
| triangle, as requested | 4,206,600 bytes (64-bit costs) or 8,413,200 (128-bit) |
| triangle, as allocated (2^20 cells) | 8 MiB or 16 MiB |
| the rest of Knuth's storage | under 100 KiB |
| packing tables (at most 48,024 cells, in 2^16) | about 1.2 MiB |
| the map itself | at most 128 KiB of nodes and 16 KiB of entries |

64-bit costs are used when W <= (2^63 - 1) / 13, about 7.09 x 10^17 (2^59.3); above that, 128-bit. So a weighted build of 1,024 keys does a few million simple steps and takes at most about 17 MiB of working memory, all released before it returns.

**Above 1,024 keys there is no such bound.** `bottom_up`'s cost depends on the weights: finding F1.

## 6. What "optimal" is established to mean

| Statement | Standing |
|---|---|
| `knuth` returns a tree of least weighted comparisons for any weights, and the leftmost optimal root at every interval | by reading (S1 to S3), given Yao's theorem as published. Tested: against every tree for n <= 8 (8 weight families, 6 random weight sets per size, so trees exhaustive, weights sampled); against the cubic recurrence for 96 sampled instances, 9 <= n < 149; two 128-bit instances. Above that the tests check only that the tree is a search tree with the reported cost. The tie rule is not tested |
| `balanced` is optimal exactly for constant weights | by reading (S7); tested against Knuth on constant weights |
| the unweighted `FrozenMap::build` gets an optimal binary tree | follows: weights all 1, `balanced` |
| each `bottom_up` join is the best tree that keeps its atoms whole | by reading (S8) |
| `bottom_up` is within 0.4% to 1.7% of the optimum | measured only, on stx_auxlib's benchmark families at 16,384 keys, per `optimal_tree.hpp:19` to `:21`. The cited document is not in this worktree. The tests establish only "a valid tree that costs no less than the optimum". It is not a bound: no worst-case ratio is claimed or known here |
| `pack` gives the least weighted node visits among packings of the given binary tree | by reading (S5). Tested against every edge cut for 300 sampled trees of n <= 12 at capacities 1 to 4; not tested as optimal at capacity 12, 24 or 48 |
| the map's layout costs at most 2% more weighted node visits than that packing | by reading (S6). The map is laid out by `relayout` with slack 2, not by the packing alone. It can also cost less than the packing, because count nodes are not pieces of the binary tree |
| the map is the best multiway tree for the weights | not established and not claimed (`tree_packing.hpp:14`). It is a near-least packing of a best (or near-best) binary tree |
| a lookup visits at most `Statistics::height` nodes | by reading (sibling file, S1). No bound on that height in n was established here: see section 8 |
| the weights mean anything about speed | measured only. The cost model counts comparisons, then node visits; time per visit is not in it |

## 7. Findings

Ranked. F1 is a defect in cost and in the facade's contract. None is a wrong tree, an index out of range, or undefined behaviour shown reachable.

### Defects

**F1. Runs of zero weight make `bottom_up` quadratic in time and memory, and above about 32,764 keys make `FrozenMap::build_weighted` fail.** `optimal_tree.hpp:544` to `:577` (the chain tables), `:371` and `:569` (strict `<`, so ties go left), `:547` (the refusal); `src/algorithms/frozen_map.cpp:129` to `:133` (the choice of `bottom_up` above 1,024 keys); `include/stxlib/frozen_map.hpp:30` to `:37` and `:85` to `:87` (the contract).
- *Cause.* Where an interval's mass is zero every tree costs 0, and the leftmost-root rule (S3) picks the first key every time: the subtree is a path to the right. A path's right spine is all of it. The next join's chain is then as long as the half, and its two tables have (s + 1)^2 cells of 16 and 8 bytes.
- *Input that shows it:* keys 0..n-1, any values, all n key weights 0 and all n + 1 gap weights 0, through `FrozenMap::build_weighted`.
  - n = 10,000: the top join's chain is 5,002 keys; about 25 million cells, in blocks of 2^25: 512 MiB + 256 MiB.
  - n = 32,762: chain 16,383; 2^28 cells; 4 GiB + 2 GiB of working memory, zero-filled, for a map of a few megabytes.
  - n = 32,764: chain 16,384; exit U4. The build fails with limit_exceeded, "the construction's table would exceed maximum_table_cells".
- *It does not need all zeros.* Weights taken from observed hit counts, where most keys were never hit, have the same shape. In the model of section 9, 600 keys with six hot keys at one end and zero elsewhere give a top chain of 299 or 304 keys, against 18 or 19 for uniform or random positive weights.
- *Against the documents.* `optimal_tree.hpp:181` to `:183` does say a join costs the square of the spines and that spines can be as long as the half, but names only "a geometric ramp" as the cause; 64-bit weights cannot sustain one for more than about 90 keys, while zero runs can be any length. The facade documents the construction as "near-optimal" with no cost, and lists limit_exceeded only for more than `key_limit` keys.
- *The tree itself is right:* in the model its cost equals the optimum on these inputs. The defect is the cost of getting it, and the refusal.
- *Standing:* by reading, and reproduced in a Python transliteration of the join (section 9). Not run on the code.
- *Suggested direction:* give zero-mass intervals the balanced tree, or break ties toward the middle of the window, or fall back to the middle key as root when a chain passes a fixed length. Any of these changes which optimal tree is returned, so the "leftmost root" statement and any golden outputs would change with it.

### Weaker than claimed, or untested

**F2. The test meant to cover long chains does not reach them.** `tests/stx_btree/optimal_tree_test.cpp:446` to `:465`. Its comment says the cubic ramp of 1,500 keys makes `bottom_up`'s "spines as long as the halves". In the model the longest chain on that input is 20 keys. So the iterative `chain_link` (audit A, A1) is exercised only on short chains, and exit U4 is never taken by any test. All-zero weights at 1,500 keys would give a chain of 752.

**F3. The facade's and the map's failure lists omit limit_exceeded from the tree construction.** `optimal_map.hpp:253` to `:256`; `include/stxlib/frozen_map.hpp:33` to `:37`, `:85` to `:87` (and the text map's lines). Exit B5 / M7 passes U4's record through with its own operation name. With F1 fixed this exit may become unreachable through the facade; until then the contract is incomplete. Also: "invalid_argument ... for weights the construction refuses" names a case that cannot happen through the facade, since `check_shape` catches the only thing the constructions refuse.

**F4. What the map lays out is not the least packing but within 2% of it.** `optimal_map.hpp:5` and `:23` to `:25` ("so that the weighted number of nodes visited is least for that tree"); `proofs/stx_btree_graph.md` section 10 ("the packing is the least ..."). `build` always runs `relayout` with the plan's slack, 2 by default and in `FrozenMap`. The bound is S6's. Documentation only.

**F5. The 128-bit path has no fit check, though the header says the constructions check.** `search_weights.hpp:16` to `:18`. Safe by range (S2); the sentence should say so. Related, at `tree_packing.hpp:433`: the two products are unchecked, and `slack_percent` is a `u64` whose `100 +` can wrap for a direct caller. Safe through `FrozenMap` up to 212 million keys by arithmetic; beyond that not verified (section 8).

**F6. `detail::Array` rounds every block up to a power of two, including one-shot exact sizes.** `array.hpp:89` to `:96`. Knuth's triangle at 1,024 keys takes 8 MiB for 4.0 MiB of cells. The map's node array, which never grows after `lay_out`, keeps up to twice its nodes for its life, and at least 16 nodes (2 KiB) for a map of one. `maximum_table_cells`' stated 2 GiB and 4 GiB still hold because the limit is itself a power of two; but `bottom_up` holds two tables at once (16 and 8 bytes a cell), 6 GiB at the limit, where `optimal_tree.hpp:93` to `:99` reads as 4 GiB.

**F7. Dead and stale text and code in `optimal_tree.hpp`.**
- `subtree_cost` (lines 442, 464, 483, 638): 16 bytes a key and a write per link, never used for a result.
- `detail::triangle_number` and `known_triangle_number` (lines 57 to 83): no caller in `src/`; only static assertions in the test. `triangle_cells` replaced them. `proofs/REPORT.md` line 519 still cites them as the fix, and its line 220 still lists `knuth_scattered` and `garsia_wachs`, which the header says were moved out.
- The comment at lines 309 and 310 describes a column-ordered triangle that no longer exists; it sits above `narrow_costs_fit`.
- Line 471: "six arguments and two locals"; the function has five parameters. The 256 bytes a level is unmeasured here.
- Line 97: "refuses with limit_exceeded before allocating" is true of Knuth, and of `bottom_up` only for the one table (exit U4).
- `optimal_map.hpp:270`: the 2^32 - 1 check cannot fire after line 260.

**F8. The packer's table offsets are summed unchecked.** `tree_packing.hpp:133`. Cannot wrap with 64-bit sizes. With 32-bit sizes it is unreachable through `OptimalMap` by address space (S2), but the pointer-width table in `proofs/REPORT.md` does not list it, and at capacity 63 a direct caller is not excluded by that argument.

### Not findings, but worth knowing

- Knuth's tie rule makes any zero-mass interval a path n deep. Through `OptimalMap` this never reaches a lookup: the packer gives such a subtree its own nodes and the relayout always replaces them with count nodes (S5, S6). A caller using `TreePacker` without `relayout` would get one key per node.
- `relayout` recomputes the count cost of each kept packed node's whole interval, so its time has a term n h_p / cap. Small when the packing is shallow; not bounded by n alone.

## 8. What was not verified

- Anything by running the code. Every statement about the C++ is from reading.
- Yao's theorem (the quadrangle inequality for C) is taken as published.
- The 256 bytes of stack a recursion level (S4): needs the compiled frame.
- The 128-bit helper calls of section 3: need the compiled objects.
- That the relayout's products at `tree_packing.hpp:433` cannot overflow 128 bits above 212,632,565 keys. It would take weights near 2^64 and a packing costing near W n; `bottom_up` gives no depth bound to rule that out.
- A bound on the map's height. Zero-mass subtrees get the least height their count allows. For Knuth's trees the known depth bounds for optimal trees (a key of weight w lies within about log base 1.618 of W / w levels of the root) would limit the rest; that was not checked against this cost model. For `bottom_up` trees nothing was established.
- `bottom_up`'s 0.4% to 1.7% and every timing in the headers: the measurements and `docs/OPTIMAL_TREES.md` are not in this worktree.
- The key traits beyond their signatures, `Vector`, and the allocator.
- Out-of-memory exits: read, never exercised. `proofs/REPORT.md` says no fault injection reaches these allocations except the facade's first.

## 9. The Python checks

Three scripts, run with Python 3 on the laptop, kept in the session's scratch directory and not in the repository. They are models written from the source, not the source.

| Script | What it did | Result |
|---|---|---|
| arithmetic | the cell counts and byte sizes at 1,024 and at the 2^28 limit; where 32-bit products wrap; the candidate bound; the 64-bit cost threshold; W n < 2^127; the key count below which the relayout's product cannot wrap; chain sizes at 32,762 to 32,764 keys | the figures quoted in S2, section 5 and F1 |
| Knuth's window | a transliteration of `knuth_by_diagonals` against an every-root recurrence that keeps the leftmost minimum, on 3,000 random instances of 0 to 14 keys (weights all zero-or-one, small, all equal, and full 64-bit); it also asserted S1's root ranges and the candidate bound | costs and every interval's root equal |
| the join | a transliteration of `bottom_up_build`, `bottom_up_join` and `chain_link`, on all-zero weights (n up to 600), six hot keys among 600, half-zero weights, uniform, random positive, and the test's cubic ramp (600 and 1,500 keys), with costs compared against the Knuth model | all-zero: a right path, top chain floor(n / 2) + 2, cells about n^2 / 2, recursion depth floor(log2 n) + 1. Hot keys at one end: chains 299 and 304. Uniform and random: 18 and 19. Cubic ramp: 18 (600 keys) and 20 (1,500 keys). Costs equal the optimum on the sparse inputs |

A model can share a misreading with the argument it checks. The checks that matter for F1 and F2 should be repeated on the code by the integrator: build all-zero weights at 1,500 keys and report the longest chain, and at 32,764 keys expect the refusal.

## Resolution of F1 and F2 (2026-12-01, after this audit)

Confirmed on the code on the M4 before the fix, through `FrozenMap::build_weighted` with every weight zero:

| Keys | Time | Peak memory |
|---:|---:|---:|
| 4,000 | 31 ms | 110 MB |
| 10,000 | 222 ms | 616 MB |
| 20,000 | 1,277 ms | 2.4 GB |
| 33,000 | refused | |

**The fix** (`optimal_tree.hpp`, `bottom_up_join`, `bottom_up_spine_limit` = 128): a join takes at most 128 keys from the top of each half's facing spine, and keeps what hangs below the last key taken whole, as one more atom. The chain is then at most 257 keys and the two tables 258^2 cells, about 1.6 MB, whatever the weights. Exit U4 (too large) can no longer be reached from a join.
- Where both spines are within the limit, the chain is the one built before, so the tree is unchanged. That is every weight set the existing tests use (their results did not move).
- On zero runs at 1,500 keys the cost is the same with the limit as without it: equal to Knuth's optimum for all-zero weights and for six hot keys at the low end, and 0.7% above it for six hot keys at the high end (that gap is the construction's own, measured both ways).

**Tests added:**
- `tests/stx_btree/optimal_tree_test.cpp`, `check_limits`: the three zero-run shapes at 1,500 keys (a valid tree, not below the optimum, within 2% of it), and sparse weights over 100,000 keys (a valid tree). This answers F2: the long-spine case is now reached on purpose.
- `tests/frozen_map_tests.cpp`, `zero_weight_runs`: 100,000 keys with every weight zero, and with six hot keys, build and answer. Before the fix this size was refused.

After the fix, 100,000 zero-weight keys build in well under a second.

F3: with a join's tables bounded, the tree construction's limit_exceeded can come only from Knuth's triangle, which the facade does not call above its own size limit; the lists stand. F4 is corrected in `proofs/stx_btree_graph.md` section 10. F5 to F8 are not changed by this: they are documentation, dead text and unchecked sums that are safe at the sizes the facade admits. They stand as written above, for a later cleanup.
