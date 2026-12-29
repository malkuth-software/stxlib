# stx_minmallocpp: growth in place and capacity out, proved by hand

This proof covers `resize_in_place` and `allocate_at_least` (`src/state/stx_minmallocpp/allocator.hpp`), as committed in `8eb7766`.

It holds for every region size, every heap history and every number of operations. It is not a bounded check: nothing in it is cut at a depth. The ESBMC and GenMC runs in `proofs/esbmc/stx_minmallocpp_growth.cpp` and `proofs/genmc/stx_minmallocpp_growth.c` are bounded checks of the same code, and nothing here depends on them.

Method:
1. Restate the allocator's state as a small set of functions on slices and units.
2. State the invariants as **local** predicates. Each one reads one run and its two neighbours, or one unit.
3. Show that each operation writes only a constant number of tag positions, plus uniform ranges.

With that, every preservation obligation is a quantifier-free formula over linear integer arithmetic (QF_LIA) in a fixed, small number of symbolic positions. It is a SAT/SMT problem of constant size, and its validity is the induction step for every N and every history. The cases are discharged by hand below. §9 gives the encoding so that a solver can repeat any case.

## 0. What is assumed

- **A1, host calls (`os.hpp`).** `commit(a, n)` either makes the pages of `[a, a+n)` readable and writable and returns true, or returns false with the range as it was. Pages committed for the first time, or again after a decommit, read as zero. `decommit` either takes the pages back or leaves them committed; neither touches any other range.
- **A2, the lock.** `LockScope` is an exchange with acquire on entry and a store with release on exit (`page.hpp`). Critical sections on `structure.lock` are totally ordered, and each happens-before the next.
- **A3, ownership (the contract, `allocator.hpp`).** A block belongs to one caller at a time. A handoff between threads is the client's own synchronisation and carries happens-before. Only the owner calls `release` or `resize_in_place` on it.
- **A4, the existing allocator.** The invariants of §1 hold at every moment the lock is free and no page is being made. They are the invariants the existing code states and keeps (`region.hpp`, `page.hpp`). This proof shows that the two new operations keep them, and that no existing reader relied on anything the new operations change (§5).

## 1. The state and its invariants

One region at a time; regions share nothing but the lists.

- `D = [d₀, N)`: the data slices. `d₀ = first_data_slice` (288, or 32 on wasm32), `N = region_slices`.
  - Units are `k = s / 16`; `d₀` and `N` are multiples of 16, so a unit is wholly data or wholly metadata.
- `λ(s)`: the tag, `run_lengths[s]`.
- `F` and `T`: the free runs and the taken runs, sets of half-open intervals.
- `L`: the names on the TLSF lists, with their list and bitmaps.
- `u(k)`, `c(k)` and `I`: `unit_used[k]`, the commit bit of unit `k`, and `idle_units`.
- `η(s)`: `slice_heads[s]` (0, or head + 1).
- For a page `p` with head `h`: `n_p = page.slices` and `b_p = page.block_bytes`. `S = 65,536`.

The invariants:

- **I1 (partition).** `F ∪ T` is a set of disjoint intervals whose union is `D`.
- **I2 (free tags).** For every `[a, b) ∈ F`: `λ(a) = λ(b−1) = b−a`.
- **I3 (taken tags).** For every `[a, b) ∈ T`: `λ(a) = λ(b−1) = 0`.
- **I4 (maximal).** No two runs of `F` are adjacent.
- **I5 (index).** `L` holds exactly the starts of the runs of `F`, each `a` in `run_list_of(b−a)`, with correct links and bitmaps.
- **I6 (used).** `u(k) = |k ∩ ⋃T|`.
- **I7 (commit).** `u(k) > 0 ⇒ c(k)`.
- **I8 (idle).** `I = |{k : c(k) ∧ u(k) = 0}|`.
- **I9 (heads).** For a published page with head `h` and run `[h, h+n)`, `η(s) = h+1` on that run. Outside every published or in-making run, `η(s) = 0`.
- **I10 (page of one block).** If `p` is a page of one block (`class_index = singleton_class`) with head `h`, then `[h, h+n_p) ∈ T`, `b_p = n_p·S`, `divide_magic = 1` and `capacity = 1`. Its block is `[base + h·S, base + (h+n_p)·S)`.
- **I11 (huge).** For a live huge record `r` at address `a`:
  - `committed(r)` is a multiple of the host page and at most `reserved(r)`;
  - `[a, a+committed)` is committed;
  - `reserved(r)` does not change while `r` is live.

Every one of I1 to I8 is local:
- I2, I3 and I4 read one run, or one run and its successor.
- I6, I7 and I8 read one unit, with I8 a count over units, which an operation changes only on the units it touches.

I9 and I10 read one page.

**L0 (reading a tag).** Assume I1 to I4, and let `x` be the first slice of some run. Then `λ(x) ≠ 0` if and only if `x` starts a free run, and then `λ(x)` is its length.
- *Proof.* By I1, `x` starts exactly one run. If the run is free, I2 gives `λ(x) = length ≥ 1`. If it is taken, I3 gives `λ(x) = 0`. ∎
- *The mirror.* Let `y` be the last slice of some run. Then `λ(y) ≠ 0` if and only if a free run ends at `y`.

## 2. The primitives the new code calls (existing, read from `region.cpp`)

| Call | Requires | Ensures |
|---|---|---|
| `remove_run(a, ℓ)` | `[a, a+ℓ) ∈ F`, listed, `λ` at both ends `ℓ` | the run is off its list; bitmaps cleared when a list empties; no tag written |
| `insert_run(a, ℓ)` | `[a, a+ℓ)` loose (in no run, not listed) | `λ(a) = λ(a+ℓ−1) = ℓ`, listed first in `run_list_of(ℓ)`, bitmaps set |
| `coalesce_and_insert(a, n)` | `[a, a+n)` loose; the slice before it, if any, is the last slice of a run; the slice after it, if any, is the first slice of a run | joins the free run ending at `a−1` and the one starting at `a+n` (L0 decides each), and files the union; I1 to I5 then hold for that region's runs |
| `commit_run(a, n)` | `[a, a+n)` loose or just taken; lock held | **true:** every unit meeting the range is committed, `u(k)` increases by `\|k ∩ [a,a+n)\|`, and I8 holds. **false:** no `u(k)` changes; units committed before the refusal are committed with `u = 0` and counted in `I`; I7 and I8 hold. |
| `give_run(a, n)` | `[a, a+n) ∈ T`'s slices, counted in `u`, now loose | decreases `u` by the slices in each unit. A unit reaching 0 is either counted in `I`, or (at the idle limit) decommitted and its bit cleared. Then `coalesce_and_insert(a, n)`. |

**commit_run.**
- *The loop.* It commits each maximal range of uncommitted units in one call to `commit_units`. On success it sets their bits and adds each to `I`. That is right for I8, because an uncommitted unit has `u = 0` by I7's contrapositive.
- *The second loop.* It runs only after every commit has succeeded. It takes `I` down for each unit whose `u` was 0, which is now committed and was counted, then adds the slices.
- *On refusal.* It returns before the second loop, so nothing is counted.

**give_run.** A unit is decommitted only when its `u` reaches 0. By I6 no taken slice is then in it, so no live block's memory is decommitted (**L-decommit**). The same holds for `decommit_idle_units`, which skips every unit with `u ≠ 0`.

## 3. `extend_run(s, n, x)` (`region.cpp`)

**Requires:** the lock; `[s, e) ∈ T` with `e = s+n`; `x ≥ 1`.

**Claim:**
- It returns true if and only if `[e, e+x) ⊆ ⋃F`. It then leaves `T' = T − {[s,e)} + {[s, e+x)}`, with I1 to I8 holding.
- When it returns false, the region's `F`, `T`, `u`, `λ` at every run end and `L` as a set are as they were. The only possible changes are units committed and idle (counted in `I`) and the list position of one run.

Let `ℓ = λ(e)` when `e < N`.

**Case A.** `e ≥ N` or `x > N−e`. It returns false with no write. Since `[e, e+x) ⊄ D`, the claim holds.

**Case B.** `ℓ < x`. `e` is the first slice of the run after `[s, e)` (I1), so by L0 either:
- that run is taken (`ℓ = 0`), and `e ∉ ⋃F`; or
- it is the free run `[e, e+ℓ)` with `ℓ < x`. By I4 the run after it is taken; `e+ℓ < e+x ≤ N`, so it exists. Hence `e+ℓ ∉ ⋃F`, with `e+ℓ < e+x`.

Either way `[e, e+x) ⊄ ⋃F`. It returns false with no write. ✓

**Case C.** `ℓ ≥ x`. By L0, `f = [e, e+ℓ) ∈ F`, so `[e, e+x) ⊆ ⋃F`. Write `t = e+x`. The steps:
1. `remove_run(e, ℓ)`: its requirement holds by I2 and I5.
2. `λ(t−1) := 0`.
3. If `ℓ > x`, `insert_run(t, ℓ−x)`: its requirement holds because `[t, e+ℓ)` is loose.

After step 3, the intended state is `T'` and `F' = F − {f} + {[t, e+ℓ) if ℓ > x}`. The obligations:

| | Holds because |
|---|---|
| I1 | `[s,e) ∪ [e,t) ∪ [t, e+ℓ)` is `[s,e) ∪ f`, re-cut |
| I3 for `[s, t)` | `λ(s) = 0` is unwritten (when `n = 1` it was both end tags of the old run, and is still the first). `λ(t−1) = 0` by step 2. |
| I2 for the remainder | by `insert_run` |
| I4 | The remainder's left neighbour is `[s, t)`, which is taken. Its right neighbour is `f`'s old one, taken or absent by I4. |
| I5 | `remove_run` and `insert_run` |
| interior tags | `λ(e−1)` and `λ(e)` are now inside `[s, t)`: never read (`region.hpp`) |
| no tag clobbered | Step 2 writes inside `f`. Its only meaning was as `f`'s last tag when `x = ℓ`, and `f` is gone. Step 3 writes inside the remainder. |

4. `commit_run(e, x)`.
   - **True:** `u` gains exactly the slices of `[e, t)`, which are now in `T'`. I6 holds, and I7 and I8 by §2. It returns true. ✓
   - **False:** `u` is unchanged and `[e, t)` is loose. Then `coalesce_and_insert(e, x)`:
     - *Backward:* `λ(e−1) = 0`, the last tag of `[s, e)`, which is unwritten. There is no merge, which is right: a taken run ends there.
     - *Forward:* if `ℓ > x`, then `λ(t) = ℓ−x ≠ 0`, so it merges with the remainder. If `ℓ = x`, then `t` is `N` or the start of a taken run (I4 for `f`), so there is no merge.
     - The run filed is `[e, e+ℓ) = f` again. `F` and `T` are as before, the end tags are I2 and I3's values, `L` holds the same names, and `f` is now first in its list.
     - Units committed before the refusal are committed and idle (§2). That costs memory, not correctness, and the contract states it.
     - It returns false. ✓

**Cost.** At most 4 list edits and 2 tag writes, plus `commit_run`, which visits at most `x/16 + 2` units with at most three host calls per range. Bounded.

## 4. `shorten_run(s, n, k)` (`region.cpp`)

**Requires:** the lock; `[s, s+n) ∈ T`; `1 ≤ k < n`; the tail's slices counted in `u`.

**Claim:** I1 to I8 hold afterwards, with `[s, s+k) ∈ T` and the tail free.

1. `λ(s+k−1) := 0`. Now `[s, s+k)` has `λ(s) = 0` (unwritten) and `λ(s+k−1) = 0`, so I3 holds.
2. `give_run(s+k, n−k)`.
   - `u` loses exactly the tail's slices, so I6 holds.
   - Every unit holding a kept slice keeps `u > 0`, so by L-decommit the kept block is never decommitted.
   - Then `coalesce_and_insert`: its backward test reads `λ(s+k−1) = 0`, so there is no merge with the kept run. Its forward test reads the next run's first tag, by L0.

Afterwards I1 to I5 hold by §2, and I7 and I8 by `give_run`. ✓

## 5. `resize_singleton(p, base, h, bytes)` (`heap.cpp`) and the readers it affects

**Requires** (from `resize_in_place` via `locate_live`):
- `p` is a published page of one block at head `h`;
- its block is live and owned by the caller (A3);
- `1 ≤ bytes ≤ largest_request`.

Let `n = p.slices` and `m = ⌈bytes/S⌉ ≥ 1`. Reading `n` outside the lock is race-free: `p.slices` is written only by `make_page` (before the page is published) and by `resize_singleton`, which only the block's owner runs. A3 orders the owner's accesses.

**Claim:**
- It returns `m·S ≥ bytes`, after which I1 to I10 hold, `p`'s run is `[h, h+m)`, and the block's first `min(n, m)·S` bytes were neither read nor written. Or it returns 0, having changed nothing the contract observes.
- It never makes a block overlap another live block.

**Cases:**
- **`m = n`.** It returns `n·S` with no write. ✓
- **`m > N − h`.** It returns 0 with no write; the block cannot fit the region.
- **Process ending.** It returns 0 before taking the lock. This is the same argument as `allocate_singleton`'s: once `process_ending` is true, only the exiting thread runs (`allocator.hpp`, "Process end").
- **Grow (`m > n`), under the lock.** It calls `extend_run(h, n, m−n)`, whose requirement is I10. If that returns false, it returns 0 and §3's false case applies. If true:
  - The run is `[h, h+m)`. Every slice in `[h+n, h+m)` was in `F`, so it belonged to no block (I1, I9): **no overlap**.
  - It stores `η := h+1` (release) on `[h+n, h+m)`, then sets `p.slices := m` and `b_p := m·S`. Those slices were free, so `η` was 0 (I9). I9 and I10 hold.
  - **Contents.** `commit_run` commits only units that were uncommitted, and those hold no taken slice (I7). The units of `[h, h+n)` are committed and skipped. The allocator writes only metadata slices. So the block's bytes `[0, n·S)` are untouched.
  - It returns `m·S`. ✓
- **Shrink (`m < n`), under the lock.**
  - It stores `η := 0` (release) on `[h+m, h+n)` first, then calls `shorten_run(h, n, m)` (§4). Then it sets `p.slices := m` and `b_p := m·S`.
  - The tail is free with `η = 0`, so I9 holds; I10 holds too.
  - By L-decommit no unit holding a kept slice is decommitted, so the first `m·S` bytes are kept.
  - It returns `m·S`. ✓

**What changed for existing code.** Before this change, a page of one block's `slices` and `block_bytes` were constant until the page was freed. Every reader of them in `src/state/stx_minmallocpp`:

| Reader | Why it still holds |
|---|---|
| `free_page` (`page.slices`) | Run by the block's owner at release (A3), so it reads the current `m` and gives back exactly `[h, h+m)`, which is I10. A page of one block reaches it only through `release_remote → free_released`: its state is `abandoned_state(1)` from the start, never any heap's `clean_state`. |
| `release_emptied` (`page.slices`) | Never reached for a page of one block (above). |
| `usable_size` (`block_bytes`) | Reads through `block_bytes_of`, a relaxed atomic. The writer, `set_block_bytes`, is atomic too, so there is no data race. The value read is `n·S` or `m·S`, each the block's usable size at an instant, which the contract allows. |
| `resize_in_place`'s class branch (`block_bytes`) | Only for class pages, whose `block_bytes` never changes after `make_page`. |
| `locate_live`, `release_common` (`divide_magic`, `capacity`) | Unchanged by resize; still 1 and 1. |
| the divide rule (`page.hpp`, `block_index`, `block_starts_at`) | With magic 1, `index = offset >> 42 = 0` and "starts" means `offset & (2⁴²−1) < 1`, so `offset = 0`, for every `offset < 2⁴²`. A grown page of one block has `offset < 2³⁰` (a region). The rule's comment said "offsets below 2^25", true only before growth; corrected in this change. |

## 6. Concurrency

The shared objects, and who touches them:

| Object | Writers | Readers outside the lock |
|---|---|---|
| region tables (`λ`, lists, `u`, `c`, `I`) | `take_run` (only via `take_run_locked`), `give_run` (`free_page`, `shorten_run`), `extend_run` and `shorten_run` (`resize_singleton`), `decommit_idle_units` (`trim_heap`), `add_region` (inside `take_run`): all under `structure.lock` | none |
| `p.slices` (page of one block) | `make_page` (pre-publication), `resize_singleton` (owner, lock held) | the owner only (A3) |
| `b_p` | `make_page` (plain, before the release store of `η`), `set_block_bytes` (relaxed atomic) | `usable_size` via `block_bytes_of` (relaxed atomic), after an acquire load of `η` |
| `η` | `make_page`, `free_page`, `resize_singleton`: release stores | `locate_live`, `release_common`: acquire loads |
| huge `committed` | `allocate_huge` (before the release of `block`), `resize_huge` (owner): atomic | `huge_usable_size`: atomic, after an acquire of `block` |

**C1 (structure).** Every write to the region tables is under the lock (above, every call site checked). By A2 the critical sections are totally ordered, so each operation sees the whole result of the last: §3 and §4 are sequential proofs, and they hold under any interleaving.

**C2 (a neighbour's later allocation).** Slices given back by a shrink can be taken only by a later `take_run`, inside a later critical section. Its `make_page` therefore happens-after this shrink's `η := 0` stores and its table edits. It overwrites `η` with its own head after writing its metadata, exactly as for any freed run.

**C3 (refusing readers).** Take a thread calling `release`, `usable_size` or `resize_in_place` on an address `v` that is not this block's start, while the block is being resized.
- `v` in `[h+n, h+m)` during a grow reads `η(v)` as 0 or `h+1`.
  - On 0 it refuses.
  - On `h+1` the offset from `h` is at least `S`. With magic 1 (§5) that is not a block start, so it refuses.
- `v` in the tail during a shrink reads `h+1`, 0, or a later page's head (C2).
  - The first two refuse, as above.
  - The last is the existing case of an address in a page being made. The existing argument (`REPORT.md`, refusal) covers it unchanged; `locate_live` is the same code.
- No path reads block memory.

**C4 (the block's own start).** `η(h)` and `p`'s `divide_magic` and `capacity` are not written by a resize. So `locate_live(base + h·S)` finds `p` throughout, and `usable_size` returns `n·S` or `m·S` (C1, §5).

**C5 (trim).** `decommit_idle_units` runs under the lock and skips units with `u ≠ 0`. By I6 and the lock (C1), it never decommits a slice of `[h, h+m)` or of the kept run.

**C6 (data races).** Every pair of conflicting accesses above is one of:
- both under the lock;
- both atomic;
- ordered by release and acquire on `η` or the huge record's `block`;
- or ordered by A3.

So the program is free of data races, and the sequential arguments of §3 to §5 are the program's behaviour.

## 7. `resize_huge(cell, a, bytes)` (`region.cpp`)

**Requires:**
- `cell` names record `r`;
- the call is the owner's (A3);
- `1 ≤ bytes ≤ largest_request`.

It reads `r.block` with acquire, and it proceeds only if that equals `a`. `reserved(r)` was written before `block`'s seq_cst store in `allocate_huge`, so the read of it is ordered. Let `w = round_up(bytes, P)` and `c = committed(r)`. Only the owner writes `committed` (A3), so `c` is current.

- **`w > reserved`.** It returns 0 with no write.
- **`w > c`.** It calls `commit([a+c, a+w))`.
  - The range is inside `[a, a+reserved)`, which is this mapping's alone: the host reserved it for this mapping only (where addresses are wide it also starts on a region boundary and shares no cell; on wasm32 it may share its cells with other mappings, never with a region, and its record is found by its start, region.hpp "huge mappings").
  - On false (A1) the range is as it was, and it returns 0 with nothing changed.
  - On true, `[a, a+w)` is committed, so I11 holds. Bytes `[0, c)` are untouched by A1.
- **`w < c`.** It calls `decommit([a+w, a+c))`. A1 touches no byte below `w`. If the host refuses, the tail stays committed, inside the reservation, so only memory is spent.
- **Finally** it stores `committed := w` and returns `w ≥ bytes`. ✓

The gained bytes are zero (A1) or left from a refused decommit. Either way they are indeterminate, as the contract states.

**No lock is needed.** The only other writer of `r` is `release_huge`, which is the owner's and so ordered (A3). `huge_usable_size` reads `committed` atomically and gets `c` or `w`.

**wasm32.** `reserved = ` the first committed size (`huge_reservation`), so `w ≤ reserved` limits growth to it, as `allocator.hpp` says.

## 8. `allocate_at_least` and `resize_in_place` on a class block (`allocator.cpp`)

**K0 (`class_of`, `layout.hpp`).** For `1 ≤ b ≤ 2¹⁹`, `class_bytes(class_of(b))` is the least class size that is at least `b`.

*Proof.* Let `ℓ = b−1`.
- **`ℓ < 128`.** The class size is `16(⌊ℓ/16⌋ + 1)`. That is greater than `ℓ`, so at least `b`. The class below is `16⌊ℓ/16⌋ ≤ ℓ < b`.
- **`ℓ ≥ 128`.** Let `o = ⌊log₂ ℓ⌋ ∈ [7, 18]` and `q = ⌊ℓ/2^(o−2)⌋ − 4 ∈ [0, 3]`, so that `ℓ = 2^o + q·2^(o−2) + ρ` with `0 ≤ ρ < 2^(o−2)`.
  - The class size is `(5+q)·2^(o−2) = 2^o + q·2^(o−2) + 2^(o−2) > ℓ`, so at least `b`.
  - The size below it is `(4+q)·2^(o−2)`, or `2^o` when `q = 0` (the previous octave's `8·2^(o−3)`). Either way it is at most `ℓ < b`.
  - So the class exceeds `b` by less than `2^(o−2) ≤ ℓ/4 < b/4`: the 25% bound. ∎

**K1 (the common path).** Its condition and steps are `allocate_common`'s token for token. The only difference is that it also returns `entry.block_bytes`.

Every write of `entry.block_bytes` (`heap.cpp`) sets it to `class_table.shapes[i].block_bytes`:
- one writes it directly;
- the other copies a class page's `block_bytes`, which `make_page` set from the same shape.

So the bytes are `class_bytes(i)`, and by K0 at least `size`.

The block is block `j < capacity = ⌊page/B⌋` of its page, at `j·B`. So `[j·B, (j+1)·B)` is inside the page and disjoint from every other block of it.

**K2 (the other paths).** `sized_refill` returns the shape's size, as in K1. `sized_general` returns `usable_size` of a block the caller now owns (A3, nothing races):
- `block_bytes` for a class block: K0, applied to the size rounded up to the alignment, which is at least `size`;
- `m·S ≥ size` for a page of one block;
- `round_up(size, P)` for a huge block (§7);
- for null, `locate_live(0)` returns none, so the result is `{null, 0}`.

**K3 (`resize_in_place` on a class block).** No write. It returns `B` when `request ≤ B`, else 0. ✓

**K4 (refusal).** When `locate_live` finds nothing, `resize_in_place` returns 0 with no write. `locate_live` is `usable_size`'s former body, moved and unchanged. It reads only the directory, `η`, and the page's metadata and free and remote words, so the existing argument that a refusal reads nothing of the address carries over unchanged.

The same stale-address case as `release` applies: an address that is now another live block's start is that block, as for `release`.

## 9. The encoding for a solver (§1's locality made explicit)

**Variables of one obligation.** The symbolic positions `s, e, t, e+ℓ` and the run before `s` and the run after `e+ℓ`. Their tags, `u` on the at most three classes of units an operation meets (wholly inside the range, and the two partial ends), and `c` on the same.

**Formula.** `Inv(window) ∧ Op(window, window′) ⇒ Inv(window′)`, with `Inv` the conjunction of I1 to I8 restricted to the window.

The window is enough: I1 to I8 are local (§1), and every write of §3 and §4 lands in the window. The conjunction over all runs and units outside the window is unchanged, by frame. So the obligation is quantifier-free linear integer arithmetic over at most about 20 integer variables, whatever `N` and the history.

**Interior units.** Units wholly inside a range are treated uniformly by `commit_run` and `give_run`. One generic interior unit stands for all of them, an induction over the loop whose step is the same formula.

Sections 3 and 4 above are the hand discharge of those formulas, case by case.

## 10. Findings

- **Corrected:** the divide-rule comment in `page.hpp` (offsets below 2^25), which a grown page of one block no longer meets. The rule itself holds for every offset below 2⁴².
- **Memory, not correctness:** a refused commit in `extend_run` can leave committed idle units beyond `idle_unit_limit`. `take_run` does the same today. Both are recovered at the next idle decision or `trim`.
- **Concision:** `allocate_at_least` repeats `allocate_common`'s body. One body returning both values, with `allocate` taking `.address`, would remove the copy, if the generated code stays the same (the coder found it identical but for one register).
