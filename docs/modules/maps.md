# Hash, ordered and frozen maps

Headers: `include/stxlib/hash_map.hpp`, `include/stxlib/ordered_map.hpp`,
`include/stxlib/frozen_map.hpp`. Namespace: `stxlib`. Tests:
`tests/hash_map_tests.cpp`, `tests/ordered_map_tests.cpp`,
`tests/frozen_map_tests.cpp`.

Maps with a stated bound on every operation for every set of keys.

| Map | Keys | Order | Change |
|---|---|---|---|
| `HashIndex`, `HashMap<Value>` | u64 | by slot | mutable |
| `HashTextIndex`, `HashTextMap<Value>` | UTF-8 text | by slot | mutable |
| `OrderedIndex`, `OrderedMap<Value>` | u64 | numeric | mutable |
| `OrderedTextIndex`, `OrderedTextMap<Value>` | UTF-8 text | byte order (code point order) | mutable |
| `FrozenMap`, `FrozenTextMap` | u64, text | ordered | built once, never changed |

## When to use which

- Looking keys up, with no need for order: a hash map.
- Walking keys in order, or finding the nearest key: an ordered map.
- A table built once and read many times (a catalogue, a lookup table): a
  frozen map. Its keys are laid out as an optimal binary search tree in
  128-byte multiway nodes, so a lookup reads few cache lines; it also keeps
  keys and values in sorted order, for `lower_bound`, positions and in-order
  iteration. `build` weighs every key and gap equally; `build_weighted`
  takes how often each key is found and each gap searched (the exact optimum
  up to `knuth_limit` keys, near-optimal above). Values are u64: map keys
  to indices of your own `Vector` for richer values. Keys must be strictly
  ascending, and the layout is a function of the keys and weights alone.

## Indexes and slots

An index maps each key to a **slot**: a small number it assigns at insertion
and takes back at erasure. Slots are dense (an erased key's slot goes to a
later key before a new one is made), and a key keeps its slot until it is
erased. A caller keeps whatever belongs to the key in its own storage,
indexed by slot.

The typed maps (`HashMap<Value>`, `OrderedMap<Value>` and their text forms)
are an index plus one `Value` per slot, in storage that never moves: a
pointer to a value stays good until that key is erased or the map is
cleared, moved from or destroyed. They iterate by slot, `0` to
`slot_end() - 1`, skipping slots not in use.

## Guarantees

- **Hash maps: bounded work.** No operation's work depends on how many keys
  the index holds, except through the height of an ordered map that keeps
  the keys of overfull cells (a logarithm, and usually not consulted). A
  find reads one cell of two cache lines; an insert is a find, one write
  and at most one cell split; an erase is a find and at most one entry
  brought back. Growth never rebuilds the index and never moves an entry.
  Keys chosen to collide cost a descent, never a scan.
- **Ordered maps: bounded work.** Every call but `clear()` and destruction
  reads a number of nodes bounded by the tree's height, at most 12 for 2^32
  keys. Nothing is linear in the number of keys. The walks (`first`, `last`,
  `at_or_after`, `after`, `before`) each answer with one descent and keep
  nothing between calls, so a walk stays good while keys are inserted and
  erased around it.
- **Determinism.** The hash functions are fixed; two runs that make the
  same calls build the same index and assign the same slots, so iteration
  order is the same in every run.
- **Failure.** `insert` reports `refused` when storage cannot be had or the
  index holds `key_limit` keys; nothing has changed then. No call fails
  fast.
- **Memory.** Everything comes from STXlib's allocator. A moved-from index
  is empty.
- **Threads.** One writer, or any number of readers and no writer.

## Example

```cpp
#include <stxlib/hash_map.hpp>
#include <stxlib/ordered_map.hpp>

stxlib::HashTextMap<Glyph> glyphs;
const stxlib::HashPut<Glyph> put = glyphs.insert(stxlib::TextView("A"));
if (put.value == nullptr) return;          // refused: nothing changed
Glyph* const found = glyphs.find(stxlib::TextView("A"));

stxlib::OrderedIndex times;
static_cast<void>(times.insert(30));
static_cast<void>(times.insert(10));
for (stxlib::HashSlot at = times.first(); at.found; at = times.after(times.key_at(at.slot))) {
    visit(times.key_at(at.slot));          // 10, then 30
}
```

## Limits

- Text keys are copied in; a key is at most `key_bytes_limit` bytes.
- An index holds at most `key_limit` (2^32 - 2) keys.
- `clear()` and destruction are linear in the keys held.
- The hash maps are not ordered; iteration is by slot.
